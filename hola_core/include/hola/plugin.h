/*
 * plugin.h — Dynamic plugin loading for Hola Agent (tools, providers, etc.).
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

/**
 * plugin.h — C Plugin SDK and loader.
 *
 * Goals:
 *   - Keep the core (agent loop, registry, providers, prompt builder, etc.) stable and small.
 *   - Allow easy extension of capabilities (especially tools) via .so plugins.
 *   - Provide a clean, versioned SDK so external developers can write plugins.
 *   - Support runtime loading/unloading without recompiling the agent binary.
 *
 * Plugin contract:
 *   A plugin .so must export a symbol:
 *     int hola_plugin_register(hola_tool_registry_t *registry, hola_plugin_desc_t *out_desc);
 *
 *   The function should register any tools (via hola_tool_registry_register) and fill
 *   out_desc with metadata. Return 0 on success, non-zero on failure.
 *
 *   Plugins may also register other things in the future (providers, memory providers, etc.)
 *   by checking the registry or using additional extension points.
 */

#ifndef HOLA_PLUGIN_H
#define HOLA_PLUGIN_H

#include "tool_registry.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Increment when the plugin ABI changes in incompatible ways.
 * v3 adds a mandatory pre-registration build/ABI handshake. */
#define HOLA_PLUGIN_API_VERSION 3

/* Every plugin built by Hola exports these symbols via
 * hola_core/plugin_build_meta.c.  The loader resolves them before calling
 * hola_plugin_register(), so stale/mixed plugins are rejected before they
 * can register tools or affect a model request. */
const char *hola_plugin_build_id(void);
unsigned hola_plugin_core_abi_version(void);
int hola_plugin_api_version(void);

typedef struct hola_plugin hola_plugin_t;

/**
 * Metadata returned by a plugin.
 */
typedef struct hola_plugin_desc {
    const char *name;           /* e.g. "git-tools" */
    const char *version;        /* e.g. "0.1.0" */
    const char *description;    /* short human description */
    int api_version;            /* must match HOLA_PLUGIN_API_VERSION at load time */
} hola_plugin_desc_t;

/**
 * Load a single plugin .so and register its contents.
 *
 * The path should be an absolute or relative path to a .so file that
 * exports `hola_plugin_register`.
 *
 * @param path   Path to the plugin shared object.
 * @param reg    The tool registry the plugin should register into.
 * @return       Loaded plugin handle on success, NULL on failure.
 *               Use hola_plugin_last_error() for details.
 */
hola_plugin_t *hola_plugin_load(const char *path, hola_tool_registry_t *reg);

/**
 * Unload a plugin. This will call the plugin's optional cleanup if provided
 * in the future, and close the dynamic library.
 *
 * Note: Currently tool entries registered by the plugin remain in the registry
 * until hola_tool_registry_destroy or explicit deregister. Future versions
 * may support plugin-owned deregistration.
 */
void hola_plugin_unload(hola_plugin_t *plugin);

/**
 * Load all plugins from a directory.
 *
 * Files matching *.so (or *.dylib on macOS) are attempted.
 * Failures for individual plugins are logged but do not stop the directory load.
 *
 * @param dir  Directory path (e.g. "./plugins" or "$HOME/.hola/plugins")
 * @param reg  Registry to register tools into.
 * @return     Number of plugins successfully loaded.
 */
int hola_plugins_load_directory(const char *dir, hola_tool_registry_t *reg);

/**
 * Like hola_plugins_load_directory, but skips any file whose name also exists
 * in skip_dir (NULL skips nothing). Used to load ~/.hola/plugins without
 * re-loading a plugin set already loaded from the binary's own directory.
 */
int hola_plugins_load_directory_except(const char *dir, hola_tool_registry_t *reg, const char *skip_dir);

/**
 * True when every plugin in dir was built with this core (same plugin ABI,
 * core ABI and build ID), or dir has no plugins. Loads nothing.
 */
bool hola_plugins_directory_compatible(const char *dir);

/**
 * Get a human-readable error from the last failed plugin operation.
 * The string is valid until the next plugin call on the current thread.
 */
const char *hola_plugin_last_error(void);

/**
 * Return the number of currently loaded plugins (tracked by the loader).
 */
size_t hola_plugins_loaded_count(void);

/**
 * Snapshot of loaded plugin descriptions. Caller must free the array with
 * hola_plugins_free_descs().
 */
hola_plugin_desc_t **hola_plugins_get_loaded_descs(size_t *out_count);
void hola_plugins_free_descs(hola_plugin_desc_t **descs, size_t count);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_PLUGIN_H */