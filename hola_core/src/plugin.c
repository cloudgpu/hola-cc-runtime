/*
 * plugin.c — Dynamic C plugin loader for Hola Agent.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 */

#include "hola/plugin.h"
#include "hola/tool_registry.h"
#include "hola/build_info.h"

#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <dirent.h>
#include <limits.h>
#include <pthread.h>
#include "hola/env.h"

/* Internal handle for a loaded plugin */
struct hola_plugin {
    void *handle;   /* from dlopen */
    char *path;
    hola_plugin_desc_t desc;
    /* room for a cleanup hook later if we need one */
};

/* last error string, kept simple */
static char last_error[512] = {0};
static bool last_error_is_compat = false;

static void set_last_error(const char *fmt, ...) {
    last_error_is_compat = false;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(last_error, sizeof(last_error), fmt, ap);
    va_end(ap);
}

static void set_compat_error(const char *fmt, ...) {
    va_list ap;
    last_error_is_compat = true;
    va_start(ap, fmt);
    vsnprintf(last_error, sizeof(last_error), fmt, ap);
    va_end(ap);
}

const char *hola_plugin_last_error(void) {
    return last_error[0] ? last_error : "";
}

/* list of loaded plugins, protected so we can query it from the outside */

typedef struct loaded_plugin_node {
    hola_plugin_t *plugin;
    struct loaded_plugin_node *next;
} loaded_plugin_node_t;

static loaded_plugin_node_t *loaded_plugins = NULL;
static pthread_mutex_t plugins_lock = PTHREAD_MUTEX_INITIALIZER;
static size_t loaded_count = 0;

static void track_plugin(hola_plugin_t *p) {
    loaded_plugin_node_t *node = calloc(1, sizeof(*node));
    node->plugin = p;
    pthread_mutex_lock(&plugins_lock);
    node->next = loaded_plugins;
    loaded_plugins = node;
    loaded_count++;
    pthread_mutex_unlock(&plugins_lock);
}

static void untrack_plugin(hola_plugin_t *p) {
    pthread_mutex_lock(&plugins_lock);
    loaded_plugin_node_t **cur = &loaded_plugins;
    while (*cur) {
        if ((*cur)->plugin == p) {
            loaded_plugin_node_t *dead = *cur;
            *cur = dead->next;
            free(dead);
            loaded_count--;
            break;
        }
        cur = &(*cur)->next;
    }
    pthread_mutex_unlock(&plugins_lock);
}

size_t hola_plugins_loaded_count(void) {
    pthread_mutex_lock(&plugins_lock);
    size_t n = loaded_count;
    pthread_mutex_unlock(&plugins_lock);
    return n;
}

/* the actual load/unload bits */

static int check_plugin_metadata(void *handle, const char *path) {
    typedef const char *(*build_id_fn_t)(void);
    typedef unsigned (*core_abi_fn_t)(void);
    typedef int (*plugin_api_fn_t)(void);
    build_id_fn_t build_id_fn = (build_id_fn_t)dlsym(handle, "hola_plugin_build_id");
    core_abi_fn_t core_abi_fn = (core_abi_fn_t)dlsym(handle, "hola_plugin_core_abi_version");
    plugin_api_fn_t plugin_api_fn = (plugin_api_fn_t)dlsym(handle, "hola_plugin_api_version");
    if (!build_id_fn || !core_abi_fn || !plugin_api_fn) {
        set_compat_error("plugin %s is missing Hola build metadata; rebuild it with this Hola tree", path);
        return -1;
    }

    int plugin_api = plugin_api_fn();
    unsigned plugin_core_abi = core_abi_fn();
    const char *plugin_build = build_id_fn();
    const char *core_build = hola_core_build_id();
    if (plugin_api != HOLA_PLUGIN_API_VERSION) {
        set_compat_error("plugin %s has plugin ABI %d (expected %d); rebuild before running Hola",
                         path, plugin_api, HOLA_PLUGIN_API_VERSION);
        return -1;
    }
    if (plugin_core_abi != hola_core_abi_version()) {
        set_compat_error("plugin %s targets core ABI %u (running core ABI %u); rebuild before running Hola",
                         path, plugin_core_abi, hola_core_abi_version());
        return -1;
    }
    if (!plugin_build || !*plugin_build) {
        set_compat_error("plugin %s has an empty build ID; rebuild before running Hola", path);
        return -1;
    }
    if (!hola_env_bool("HOLA_ALLOW_MIXED_PLUGIN_BUILD", false) &&
        strcmp(plugin_build, core_build) != 0) {
        set_compat_error("plugin %s build ID '%s' does not match running core '%s'; rebuild/reinstall as one set",
                         path, plugin_build, core_build);
        return -1;
    }
    return 0;
}


hola_plugin_t *hola_plugin_load(const char *path, hola_tool_registry_t *reg) {
    last_error_is_compat = false;
    if (!path || !reg) {
        set_last_error("invalid arguments to hola_plugin_load");
        return NULL;
    }

    hola_plugin_t *p = calloc(1, sizeof(*p));
    if (!p) {
        set_last_error("out of memory");
        return NULL;
    }

    p->path = strdup(path);
    if (!p->path) {
        free(p);
        set_last_error("out of memory (path)");
        return NULL;
    }

    p->handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!p->handle) {
        set_last_error("dlopen(%s) failed: %s", path, dlerror());
        goto fail;
    }

    /* Resolve build metadata BEFORE registration. A stale plugin must not
     * get a chance to register tools and only then discover it is invalid. */
    if (check_plugin_metadata(p->handle, path) != 0) goto fail;

    /* Look for the standard registration entry point only after metadata
     * compatibility has been established. */
    typedef int (*register_fn_t)(hola_tool_registry_t *, hola_plugin_desc_t *);
    register_fn_t reg_fn = (register_fn_t)dlsym(p->handle, "hola_plugin_register");

    if (!reg_fn) {
        set_last_error("plugin %s does not export hola_plugin_register", path);
        goto fail;
    }

    /* Snapshot registry count so we can roll back any tools registered by a
     * plugin whose api_version we reject. */
    size_t pre_count = hola_tool_registry_count(reg);

    int rc = reg_fn(reg, &p->desc);
    if (rc != 0) {
        set_last_error("hola_plugin_register failed for %s (returned %d)", path, rc);
        goto fail;
    }

    if (p->desc.api_version != HOLA_PLUGIN_API_VERSION) {
        set_compat_error("plugin %s has incompatible api_version %d (expected %d)",
                        path, p->desc.api_version, HOLA_PLUGIN_API_VERSION);
        /* Roll back tools that were registered before the version mismatch was
         * detected.  Plugins added at the head, so deregistering the newest
         * names until the original count is restored removes only this
         * plugin's additions. */
        while (hola_tool_registry_count(reg) > pre_count) {
            hola_tool_entry_t *e = reg->head;
            if (e) hola_tool_registry_deregister(reg, e->name);
            else break;
        }
        goto fail;
    }

    if (!p->desc.name) p->desc.name = "unnamed-plugin";

    track_plugin(p);
    return p;

fail:
    if (p->handle) dlclose(p->handle);
    free(p->path);
    free(p);
    return NULL;
}

void hola_plugin_unload(hola_plugin_t *plugin) {
    if (!plugin) return;

    untrack_plugin(plugin);

    if (plugin->handle) {
        /* In the future we could look for hola_plugin_cleanup symbol here */
        dlclose(plugin->handle);
    }
    free(plugin->path);
    free(plugin);
}

/* loading everything from a directory */

static int ends_with_so(const char *name) {
    size_t len = strlen(name);
    return len > 3 && strcmp(name + len - 3, ".so") == 0;
}

static int ends_with_dll(const char *name) {
    size_t len = strlen(name);
    return len > 4 && strcmp(name + len - 4, ".dll") == 0;
}

static int same_file_in_dir(const char *dir, const char *name) {
    if (!dir || !*dir) return 0;
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fclose(f);
    return 1;
}

bool hola_plugins_directory_compatible(const char *dir) {
    DIR *d = dir ? opendir(dir) : NULL;
    if (!d) return true;
    bool ok = true;
    struct dirent *ent;
    while (ok && (ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        if (!ends_with_so(ent->d_name) && !ends_with_dll(ent->d_name)) continue;
        char fullpath[PATH_MAX];
        snprintf(fullpath, sizeof(fullpath), "%s/%s", dir, ent->d_name);
        void *handle = dlopen(fullpath, RTLD_LAZY | RTLD_LOCAL);
        if (!handle) continue;
        if (check_plugin_metadata(handle, fullpath) != 0) ok = false;
        dlclose(handle);
    }
    closedir(d);
    last_error_is_compat = false;
    return ok;
}

int hola_plugins_load_directory(const char *dir, hola_tool_registry_t *reg) {
    return hola_plugins_load_directory_except(dir, reg, NULL);
}

int hola_plugins_load_directory_except(const char *dir, hola_tool_registry_t *reg, const char *skip_dir) {
    if (!dir || !reg) return 0;

    DIR *d = opendir(dir);
    if (!d) {
        /* Not an error — the directory may simply not exist */
        return 0;
    }

    int loaded = 0;
    bool compat_failed = false;
    struct dirent *ent;

    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        if (!ends_with_so(ent->d_name) && !ends_with_dll(ent->d_name)) continue;
        if (same_file_in_dir(skip_dir, ent->d_name)) continue;

        char fullpath[PATH_MAX];
        snprintf(fullpath, sizeof(fullpath), "%s/%s", dir, ent->d_name);

        hola_plugin_t *p = hola_plugin_load(fullpath, reg);
        if (p) {
            loaded++;
        } else {
            if (last_error_is_compat) compat_failed = true;
            fprintf(stderr, "[hola-plugin] failed to load %s: %s\n",
                    fullpath, hola_plugin_last_error());
        }
    }

    closedir(d);
    if (compat_failed) {
        fprintf(stderr,
                "[hola-plugin] FATAL: incompatible plugin/build set detected. "
                "Hola is stopping before any provider/model request. Rebuild and install all components together.\n");
        exit(78); /* EX_CONFIG */
    }
    return loaded;
}

/* cheap introspection so callers can see what's loaded */

hola_plugin_desc_t **hola_plugins_get_loaded_descs(size_t *out_count) {
    pthread_mutex_lock(&plugins_lock);

    size_t n = loaded_count;
    if (out_count) *out_count = n;

    if (n == 0) {
        pthread_mutex_unlock(&plugins_lock);
        return NULL;
    }

    hola_plugin_desc_t **arr = calloc(n + 1, sizeof(*arr));
    loaded_plugin_node_t *node = loaded_plugins;
    size_t i = 0;
    while (node && i < n) {
        /* We return copies of the desc to avoid lifetime issues */
        hola_plugin_desc_t *copy = calloc(1, sizeof(*copy));
        if (node->plugin->desc.name)     copy->name = strdup(node->plugin->desc.name);
        if (node->plugin->desc.version)  copy->version = strdup(node->plugin->desc.version);
        if (node->plugin->desc.description) copy->description = strdup(node->plugin->desc.description);
        copy->api_version = node->plugin->desc.api_version;
        arr[i++] = copy;
        node = node->next;
    }

    pthread_mutex_unlock(&plugins_lock);
    return arr;
}

void hola_plugins_free_descs(hola_plugin_desc_t **descs, size_t count) {
    if (!descs) return;
    for (size_t i = 0; i < count; i++) {
        if (descs[i]) {
            free((void*)descs[i]->name);
            free((void*)descs[i]->version);
            free((void*)descs[i]->description);
            free(descs[i]);
        }
    }
    free(descs);
}