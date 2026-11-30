#include <gedit/gedit-window.h>
#include <gedit/gedit-window-activatable.h>
#include <gedit/gedit-document.h>
#include <libpeas/peas.h>
#include <tepl/tepl.h>
#include <gtk/gtk.h>
#include <gio/gunixinputstream.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

void hl_lib_init(void);
int hl_lib_try(void (*fn)(void *), void *userdata);
const char *hl_lib_last_error(void);
void hl_lib_set_log_fd(int fd);
void hl_lib_set_root(const char *path);
void hl_lib_cancel(void);
const char *hl_fn_run_task(const char *task);

#define GEDIT_AGENT_TYPE_PLUGIN (gedit_agent_plugin_get_type())
G_DECLARE_FINAL_TYPE(GeditAgentPlugin, gedit_agent_plugin, GEDIT_AGENT, PLUGIN, PeasExtensionBase)

struct _GeditAgentPlugin {
    PeasExtensionBase parent;
    GeditWindow *window;
    GtkWidget *entry;
    GtkWidget *run;
    GtkWidget *stop;
    GtkWidget *spinner;
    GtkWidget *view;
    GtkTextBuffer *log;
    TeplPanelItem *item;
    gboolean busy;
};

enum { PROP_0, PROP_WINDOW };

typedef struct {
    GeditAgentPlugin *plugin;
    char *root;
    char *task;
    char *result;
    char *error;
} job_t;

static GAsyncQueue *g_jobs;
static GeditAgentPlugin *g_current;
static GMutex g_current_lock;

static void window_activatable_iface_init(GeditWindowActivatableInterface *iface);

G_DEFINE_DYNAMIC_TYPE_EXTENDED(GeditAgentPlugin, gedit_agent_plugin, PEAS_TYPE_EXTENSION_BASE, 0,
                               G_IMPLEMENT_INTERFACE_DYNAMIC(GEDIT_TYPE_WINDOW_ACTIVATABLE,
                                                             window_activatable_iface_init))

static void log_append(GeditAgentPlugin *self, const char *text) {
    GtkTextIter end;
    gtk_text_buffer_get_end_iter(self->log, &end);
    gtk_text_buffer_insert(self->log, &end, text, -1);
    gtk_text_buffer_get_end_iter(self->log, &end);
    GtkTextMark *mark = gtk_text_buffer_get_mark(self->log, "end");
    gtk_text_buffer_move_mark(self->log, mark, &end);
    gtk_text_view_scroll_mark_onscreen(GTK_TEXT_VIEW(self->view), mark);
}

static void set_running(GeditAgentPlugin *self, gboolean running) {
    self->busy = running;
    gtk_widget_set_sensitive(self->run, !running);
    gtk_widget_set_sensitive(self->entry, !running);
    gtk_widget_set_sensitive(self->stop, running);
    if (running) gtk_spinner_start(GTK_SPINNER(self->spinner));
    else gtk_spinner_stop(GTK_SPINNER(self->spinner));
}

static char *project_root(const char *dir) {
    char *cur = g_strdup(dir);
    while (cur && *cur) {
        char *git = g_build_filename(cur, ".git", NULL);
        gboolean found = g_file_test(git, G_FILE_TEST_EXISTS);
        g_free(git);
        if (found) return cur;
        char *parent = g_path_get_dirname(cur);
        if (g_strcmp0(parent, cur) == 0) { g_free(parent); break; }
        g_free(cur);
        cur = parent;
    }
    g_free(cur);
    return g_strdup(dir);
}

static char *document_path(GeditDocument *doc) {
    if (!doc) return NULL;
    GtkSourceFile *file = gedit_document_get_file(doc);
    GFile *location = file ? gtk_source_file_get_location(file) : NULL;
    return location ? g_file_get_path(location) : NULL;
}

typedef struct {
    GtkTextBuffer *buffer;
    int line;
} reload_t;

static void reload_done(GObject *source, GAsyncResult *res, gpointer data) {
    reload_t *r = data;
    if (gtk_source_file_loader_load_finish(GTK_SOURCE_FILE_LOADER(source), res, NULL)) {
        GtkTextIter it;
        gtk_text_buffer_get_iter_at_line(r->buffer, &it, r->line);
        gtk_text_buffer_place_cursor(r->buffer, &it);
    }
    g_object_unref(r->buffer);
    g_free(r);
    g_object_unref(source);
}

static void reload_changed_files(GeditAgentPlugin *self) {
    GList *docs = gedit_window_get_documents(self->window);
    for (GList *l = docs; l; l = l->next) {
        GeditDocument *doc = GEDIT_DOCUMENT(l->data);
        GtkSourceFile *file = gedit_document_get_file(doc);
        if (!file || !gtk_source_file_get_location(file)) continue;
        gtk_source_file_check_file_on_disk(file);
        if (!gtk_source_file_is_externally_modified(file) ||
            gtk_text_buffer_get_modified(GTK_TEXT_BUFFER(doc)))
            continue;
        reload_t *r = g_new0(reload_t, 1);
        r->buffer = g_object_ref(GTK_TEXT_BUFFER(doc));
        GtkTextIter cur;
        gtk_text_buffer_get_iter_at_mark(r->buffer, &cur, gtk_text_buffer_get_insert(r->buffer));
        r->line = gtk_text_iter_get_line(&cur);
        GtkSourceFileLoader *loader = gtk_source_file_loader_new(GTK_SOURCE_BUFFER(doc), file);
        gtk_source_file_loader_load_async(loader, G_PRIORITY_DEFAULT, NULL, NULL, NULL, NULL, reload_done, r);
    }
    g_list_free(docs);
}

static void read_line_cb(GObject *source, GAsyncResult *res, gpointer data) {
    GDataInputStream *in = G_DATA_INPUT_STREAM(source);
    gsize len = 0;
    char *line = g_data_input_stream_read_line_finish_utf8(in, res, &len, NULL);
    if (!line) return;
    g_mutex_lock(&g_current_lock);
    GeditAgentPlugin *self = g_current ? g_object_ref(g_current) : NULL;
    g_mutex_unlock(&g_current_lock);
    if (self) {
        log_append(self, line);
        log_append(self, "\n");
        g_object_unref(self);
    }
    g_free(line);
    g_data_input_stream_read_line_async(in, G_PRIORITY_DEFAULT, NULL, read_line_cb, NULL);
}

static gboolean job_finished(gpointer data) {
    job_t *job = data;
    GeditAgentPlugin *self = job->plugin;
    if (job->error) {
        log_append(self, "error: ");
        log_append(self, job->error);
        log_append(self, "\n\n");
    } else {
        log_append(self, job->result ? job->result : "");
        log_append(self, "\n\n");
    }
    g_mutex_lock(&g_current_lock);
    if (g_current == self) g_current = NULL;
    g_mutex_unlock(&g_current_lock);
    if (self->window) {
        set_running(self, FALSE);
        reload_changed_files(self);
    }
    g_object_unref(self);
    g_free(job->root);
    g_free(job->task);
    g_free(job->result);
    g_free(job->error);
    g_free(job);
    return G_SOURCE_REMOVE;
}

static void call_run_task(void *data) {
    job_t *job = data;
    job->result = g_strdup(hl_fn_run_task(job->task));
}

static gpointer worker_main(gpointer data) {
    int fd = GPOINTER_TO_INT(data);
    hl_lib_init();
    hl_lib_set_log_fd(fd);
    for (;;) {
        job_t *job = g_async_queue_pop(g_jobs);
        hl_lib_set_root(job->root);
        if (hl_lib_try(call_run_task, job) != 0)
            job->error = g_strdup(hl_lib_last_error());
        g_idle_add(job_finished, job);
    }
    return NULL;
}

static void start_worker(void) {
    static gsize once;
    if (!g_once_init_enter(&once)) return;
    int fds[2];
    if (pipe(fds) != 0) {
        g_once_init_leave(&once, 1);
        return;
    }
    g_jobs = g_async_queue_new();
    GInputStream *raw = g_unix_input_stream_new(fds[0], TRUE);
    GDataInputStream *in = g_data_input_stream_new(raw);
    g_object_unref(raw);
    g_data_input_stream_read_line_async(in, G_PRIORITY_DEFAULT, NULL, read_line_cb, NULL);
    g_thread_unref(g_thread_new("hola-cc-agent", worker_main, GINT_TO_POINTER(fds[1])));
    g_once_init_leave(&once, 1);
}

static char *build_task(GeditAgentPlugin *self, const char *request, const char *path) {
    GString *task = g_string_new(request);
    GeditDocument *doc = gedit_window_get_active_document(self->window);
    if (path) g_string_append_printf(task, "\n\nThe user is editing %s in gedit.", path);
    GtkTextIter a, b;
    if (doc && gtk_text_buffer_get_selection_bounds(GTK_TEXT_BUFFER(doc), &a, &b)) {
        char *sel = gtk_text_buffer_get_text(GTK_TEXT_BUFFER(doc), &a, &b, FALSE);
        g_string_append_printf(task, " Selected lines %d-%d:\n```\n%s\n```",
                               gtk_text_iter_get_line(&a) + 1, gtk_text_iter_get_line(&b) + 1, sel);
        g_free(sel);
    }
    return g_string_free(task, FALSE);
}

static void on_run(GtkWidget *widget, gpointer data) {
    GeditAgentPlugin *self = data;
    if (self->busy || !g_jobs) return;
    const char *request = gtk_entry_get_text(GTK_ENTRY(self->entry));
    if (!request || !*request) return;
    g_mutex_lock(&g_current_lock);
    gboolean taken = g_current != NULL;
    g_mutex_unlock(&g_current_lock);
    if (taken) {
        log_append(self, "The agent is busy in another window.\n\n");
        return;
    }
    GeditDocument *doc = gedit_window_get_active_document(self->window);
    if (doc && gtk_text_buffer_get_modified(GTK_TEXT_BUFFER(doc))) {
        log_append(self, "Save the file first (Ctrl+S): the agent edits the copy on disk.\n\n");
        return;
    }
    char *path = document_path(doc);
    char *dir = path ? g_path_get_dirname(path) : g_get_current_dir();
    job_t *job = g_new0(job_t, 1);
    job->plugin = g_object_ref(self);
    job->root = project_root(dir);
    job->task = build_task(self, request, path);
    char *head = g_strdup_printf("› %s\n  (in %s)\n", request, job->root);
    log_append(self, head);
    g_free(head);
    g_mutex_lock(&g_current_lock);
    g_current = self;
    g_mutex_unlock(&g_current_lock);
    set_running(self, TRUE);
    gtk_entry_set_text(GTK_ENTRY(self->entry), "");
    g_async_queue_push(g_jobs, job);
    g_free(dir);
    g_free(path);
}

static void on_stop(GtkWidget *widget, gpointer data) {
    GeditAgentPlugin *self = data;
    if (self->busy) hl_lib_cancel();
}

static GtkWidget *build_panel(GeditAgentPlugin *self) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_container_set_border_width(GTK_CONTAINER(box), 6);
    self->entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(self->entry), "Ask the agent, e.g. fix the failing test");
    g_signal_connect(self->entry, "activate", G_CALLBACK(on_run), self);
    gtk_box_pack_start(GTK_BOX(box), self->entry, FALSE, FALSE, 0);

    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    self->run = gtk_button_new_with_label("Run");
    self->stop = gtk_button_new_with_label("Stop");
    self->spinner = gtk_spinner_new();
    g_signal_connect(self->run, "clicked", G_CALLBACK(on_run), self);
    g_signal_connect(self->stop, "clicked", G_CALLBACK(on_stop), self);
    gtk_box_pack_start(GTK_BOX(row), self->run, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), self->stop, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(row), self->spinner, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), row, FALSE, FALSE, 0);

    self->log = gtk_text_buffer_new(NULL);
    GtkTextIter end;
    gtk_text_buffer_get_end_iter(self->log, &end);
    gtk_text_buffer_create_mark(self->log, "end", &end, FALSE);
    self->view = gtk_text_view_new_with_buffer(self->log);
    gtk_text_view_set_editable(GTK_TEXT_VIEW(self->view), FALSE);
    gtk_text_view_set_monospace(GTK_TEXT_VIEW(self->view), TRUE);
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(self->view), GTK_WRAP_WORD_CHAR);
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_container_add(GTK_CONTAINER(scroll), self->view);
    gtk_box_pack_start(GTK_BOX(box), scroll, TRUE, TRUE, 0);

    gtk_widget_show_all(box);
    set_running(self, FALSE);
    log_append(self, "A coding agent written in hola-cc, running as a library inside gedit.\n"
                     "Describe a task; it works on the project of the open file.\n\n");
    return box;
}

static void gedit_agent_plugin_activate(GeditWindowActivatable *activatable) {
    GeditAgentPlugin *self = GEDIT_AGENT_PLUGIN(activatable);
    start_worker();
    GtkWidget *box = build_panel(self);
    self->item = tepl_panel_item_new(box, "hola-cc-agent", "Hola-cc Agent", "system-run-symbolic", 101);
    tepl_panel_add(gedit_window_get_side_panel(self->window), self->item);
}

static void gedit_agent_plugin_deactivate(GeditWindowActivatable *activatable) {
    GeditAgentPlugin *self = GEDIT_AGENT_PLUGIN(activatable);
    g_mutex_lock(&g_current_lock);
    if (g_current == self) {
        hl_lib_cancel();
        g_current = NULL;
    }
    g_mutex_unlock(&g_current_lock);
    if (self->item) {
        tepl_panel_remove(gedit_window_get_side_panel(self->window), self->item);
        g_clear_object(&self->item);
    }
    g_clear_object(&self->log);
}

static void gedit_agent_plugin_set_property(GObject *object, guint prop_id, const GValue *value, GParamSpec *pspec) {
    GeditAgentPlugin *self = GEDIT_AGENT_PLUGIN(object);
    if (prop_id == PROP_WINDOW) self->window = GEDIT_WINDOW(g_value_dup_object(value));
    else G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
}

static void gedit_agent_plugin_get_property(GObject *object, guint prop_id, GValue *value, GParamSpec *pspec) {
    GeditAgentPlugin *self = GEDIT_AGENT_PLUGIN(object);
    if (prop_id == PROP_WINDOW) g_value_set_object(value, self->window);
    else G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
}

static void gedit_agent_plugin_dispose(GObject *object) {
    GeditAgentPlugin *self = GEDIT_AGENT_PLUGIN(object);
    g_clear_object(&self->window);
    G_OBJECT_CLASS(gedit_agent_plugin_parent_class)->dispose(object);
}

static void gedit_agent_plugin_class_init(GeditAgentPluginClass *klass) {
    GObjectClass *object_class = G_OBJECT_CLASS(klass);
    object_class->set_property = gedit_agent_plugin_set_property;
    object_class->get_property = gedit_agent_plugin_get_property;
    object_class->dispose = gedit_agent_plugin_dispose;
    g_object_class_override_property(object_class, PROP_WINDOW, "window");
}

static void gedit_agent_plugin_class_finalize(GeditAgentPluginClass *klass) {}

static void gedit_agent_plugin_init(GeditAgentPlugin *self) {}

static void window_activatable_iface_init(GeditWindowActivatableInterface *iface) {
    iface->activate = gedit_agent_plugin_activate;
    iface->deactivate = gedit_agent_plugin_deactivate;
}

G_MODULE_EXPORT void peas_register_types(PeasObjectModule *module) {
    g_type_module_use(G_TYPE_MODULE(module));
    gedit_agent_plugin_register_type(G_TYPE_MODULE(module));
    peas_object_module_register_extension_type(module, GEDIT_TYPE_WINDOW_ACTIVATABLE, GEDIT_AGENT_TYPE_PLUGIN);
}
