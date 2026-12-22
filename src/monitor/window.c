#define _GNU_SOURCE
/* The System Monitor window: a title bar with tabs (CPU, Memory, GPU, Disk, Network), the process table, and a
 * panel of live graphs and figures for the chosen tab.
 *
 * The table updates in place each interval, so the selection and scroll position stay. Processes are ended
 * with SIGTERM (Quit) or SIGKILL (Force Quit); another user's process asks for permission through pkexec. */
#include "monitor.h"
#include <errno.h>
#include <gio/gdesktopappinfo.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

enum {
    C_PID, C_ICON, C_NAME, C_USER, C_CPU, C_TIME, C_THREADS, C_MEM, C_SHARED, C_SWAP, C_READ, C_WRITE,
    C_READ_TOTAL, C_WRITE_TOTAL, C_GPU, C_GPU_MEM, C_SOCKETS, C_PORTS, C_COMMAND, C_UID, C_KERNEL, C_IO_KNOWN,
    C_GPU_KNOWN, C_SEARCH, C_NICE, C_STATE, N_COLUMNS
};

typedef enum { F_TEXT, F_INT, F_PERCENT, F_BYTES, F_RATE, F_DURATION, F_BYTES_IO, F_RATE_IO, F_GPU_PERCENT,
               F_GPU_BYTES, F_SOCKETS } Format;

/* The table's columns and the tabs that show them. */
#define ON(t) (1u << (t))
static const struct {
    const char *title;
    int column;
    Format format;
    guint tabs;
    int width;
} table[] = {
    {"% CPU", C_CPU, F_PERCENT, ON(TAB_CPU) | ON(TAB_GPU), 70},
    {"CPU Time", C_TIME, F_DURATION, ON(TAB_CPU), 90},
    {"Memory", C_MEM, F_BYTES, ON(TAB_MEMORY), 90},
    {"Shared", C_SHARED, F_BYTES, ON(TAB_MEMORY), 90},
    {"Swap", C_SWAP, F_BYTES, ON(TAB_MEMORY), 80},
    {"% GPU", C_GPU, F_GPU_PERCENT, ON(TAB_GPU), 70},
    {"GPU Memory", C_GPU_MEM, F_GPU_BYTES, ON(TAB_GPU), 100},
    {"Read/s", C_READ, F_RATE_IO, ON(TAB_DISK), 90},
    {"Written/s", C_WRITE, F_RATE_IO, ON(TAB_DISK), 90},
    {"Bytes Read", C_READ_TOTAL, F_BYTES_IO, ON(TAB_DISK), 100},
    {"Bytes Written", C_WRITE_TOTAL, F_BYTES_IO, ON(TAB_DISK), 100},
    {"Connections", C_SOCKETS, F_SOCKETS, ON(TAB_NETWORK), 100},
    {"Listening On", C_PORTS, F_TEXT, ON(TAB_NETWORK), 140},
    {"Threads", C_THREADS, F_INT, ON(TAB_CPU) | ON(TAB_MEMORY), 70},
    {"PID", C_PID, F_INT, 0x1f, 70},
    {"User", C_USER, F_TEXT, 0x1f, 100},
};

static const char *const tab_names[TABS] = {"cpu", "memory", "gpu", "disk", "network"};
static const char *const tab_titles[TABS] = {"CPU", "Memory", "GPU", "Disk", "Network"};
static const int default_sort[TABS] = {C_CPU, C_MEM, C_GPU_MEM, C_WRITE, C_SOCKETS};

typedef struct Info Info;

typedef struct {
    GtkWidget *window, *tabs[TABS], *search, *stop, *info, *subtitle, *stack, *scroll, *empty;
    GtkListStore *store;
    GtkTreeModel *filter, *sort;
    GtkTreeView *view;
    GtkTreeViewColumn *name_column, *columns[G_N_ELEMENTS(table)];
    GHashTable *rows;  /* pid → Row */
    GHashTable *icons; /* lowercase program name → GIcon */
    Tab tab;
    int sort_column[TABS];
    GtkSortType sort_order[TABS];
    char *view_mode;
    guint timer;
    GSList *infos;
    gboolean switching;
    /* CPU */
    GtkWidget *cpu_ring, *cpu_graph, *cpu_bars, *cpu_system, *cpu_user, *cpu_idle, *cpu_model;
    GtkWidget *cpu_threads, *cpu_processes, *cpu_load, *cpu_uptime, *cpu_speed, *cpu_temp;
    /* memory */
    GtkWidget *mem_ring, *mem_state, *mem_graph, *mem_physical, *mem_used, *mem_cached, *mem_swap;
    GtkWidget *mem_app, *mem_kernel, *mem_shared, *mem_compressed;
    /* GPU */
    GtkWidget *gpu_ring, *gpu_name, *gpu_driver, *gpu_graph, *gpu_vram_graph, *gpu_vram, *gpu_temp, *gpu_power;
    GtkWidget *gpu_clock, *gpu_mem_clock, *gpu_fan, *gpu_codec;
    /* disk */
    GtkWidget *disk_graph, *disk_reads, *disk_writes, *disk_reads_rate, *disk_writes_rate;
    GtkWidget *disk_read, *disk_written, *disk_read_rate, *disk_write_rate, *volumes;
    /* network */
    GtkWidget *net_graph, *net_packets_in, *net_packets_out, *net_packets_in_rate, *net_packets_out_rate;
    GtkWidget *net_received, *net_sent, *net_received_rate, *net_sent_rate, *ifaces;
} Win;

struct Info {
    Win *win;
    int pid;
    guint64 start_ticks;
    GtkWidget *window, *name, *values[16], *command, *quit, *force;
    gboolean ended;
};

static void refresh(Win *w, gboolean take_sample);
static void open_info(Win *w, int pid);

/* ---- Small helpers ---- */

static void destroy_child(GtkWidget *child, gpointer unused) { (void)unused; gtk_widget_destroy(child); }

static GtkWidget *label_new(const char *text, const char *style, float xalign) {
    GtkWidget *l = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(l), xalign);
    if (style) gtk_style_context_add_class(gtk_widget_get_style_context(l), style);
    return l;
}

static void set_label(GtkWidget *l, char *owned) {
    if (g_strcmp0(gtk_label_get_text(GTK_LABEL(l)), owned)) gtk_label_set_text(GTK_LABEL(l), owned);
    g_free(owned);
}

static GtkWidget *card_new(const char *title, GtkWidget **detail) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_style_context_add_class(gtk_widget_get_style_context(box), "sm-card");
    /* Figures keep their natural width; only graphs take the room that is left. */
    gtk_widget_set_hexpand(box, FALSE);
    if (title) {
        GtkWidget *head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        gtk_box_pack_start(GTK_BOX(head), label_new(title, "sm-card-title", 0), FALSE, FALSE, 0);
        if (detail) {
            *detail = label_new("", "sm-card-detail", 1);
            gtk_label_set_ellipsize(GTK_LABEL(*detail), PANGO_ELLIPSIZE_END);
            gtk_label_set_max_width_chars(GTK_LABEL(*detail), 16);
            gtk_box_pack_end(GTK_BOX(head), *detail, TRUE, TRUE, 0);
        }
        gtk_box_pack_start(GTK_BOX(box), head, FALSE, FALSE, 0);
    }
    return box;
}

static GtkWidget *dot(const char *which) {
    GtkWidget *d = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_valign(d, GTK_ALIGN_CENTER);
    gtk_style_context_add_class(gtk_widget_get_style_context(d), "sm-dot");
    gtk_style_context_add_class(gtk_widget_get_style_context(d), which);
    return d;
}

/* A row "key ........ value" in a grid; returns the value label. */
static GtkWidget *stat_row(GtkWidget *grid, int row, const char *key, const char *dot_class) {
    GtkWidget *k = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    if (dot_class) gtk_box_pack_start(GTK_BOX(k), dot(dot_class), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(k), label_new(key, "sm-key", 0), FALSE, FALSE, 0);
    GtkWidget *v = label_new("–", "sm-value", 1);
    gtk_widget_set_hexpand(v, TRUE);
    gtk_grid_attach(GTK_GRID(grid), k, 0, row, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), v, 1, row, 1, 1);
    return v;
}

static GtkWidget *stat_grid(void) {
    GtkWidget *g = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(g), 5);
    gtk_grid_set_column_spacing(GTK_GRID(g), 18);
    return g;
}

static char *fmt_percent(double v) { return g_strdup_printf("%.0f%%", v); }
static char *fmt_rate(double v) { return format_rate(v); }

/* ---- Process icons, from the installed apps ---- */

static void add_icon(GHashTable *icons, const char *key, GIcon *icon) {
    if (!key || !*key || !icon) return;
    g_autofree char *base = g_path_get_basename(key);
    char *lower = g_ascii_strdown(base, -1);
    if (g_hash_table_contains(icons, lower)) { g_free(lower); return; }
    g_hash_table_insert(icons, lower, g_object_ref(icon));
}

static GHashTable *build_icons(void) {
    GHashTable *icons = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
    GList *apps = g_app_info_get_all();
    for (GList *l = apps; l; l = l->next) {
        GAppInfo *app = l->data;
        GIcon *icon = g_app_info_get_icon(app);
        if (!icon) continue;
        add_icon(icons, g_app_info_get_executable(app), icon);
        if (G_IS_DESKTOP_APP_INFO(app)) {
            add_icon(icons, g_desktop_app_info_get_startup_wm_class(G_DESKTOP_APP_INFO(app)), icon);
            const char *id = g_app_info_get_id(app);
            if (id) {
                g_autofree char *stem = g_strndup(id, strlen(id) - (g_str_has_suffix(id, ".desktop") ? 8 : 0));
                const char *dot_at = strrchr(stem, '.');
                add_icon(icons, dot_at ? dot_at + 1 : stem, icon); /* org.gnome.Nautilus → nautilus */
                add_icon(icons, stem, icon);
            }
        }
    }
    g_list_free_full(apps, g_object_unref);
    return icons;
}

static GIcon *icon_for(Win *w, Proc *p) {
    if (p->kernel) return NULL;
    g_autofree char *exe = p->exe ? g_ascii_strdown(p->exe, -1) : NULL;
    g_autofree char *comm = g_ascii_strdown(p->comm, -1);
    GIcon *icon = exe ? g_hash_table_lookup(w->icons, exe) : NULL;
    return icon ? icon : g_hash_table_lookup(w->icons, comm);
}

/* ---- The table ---- */

static void cell_text(GtkTreeViewColumn *col, GtkCellRenderer *cell, GtkTreeModel *model, GtkTreeIter *iter,
                      gpointer data) {
    (void)col;
    Format format = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(cell), "format"));
    int column = GPOINTER_TO_INT(data);
    g_autofree char *text = NULL;
    gboolean dim = FALSE;
    gboolean io_known, gpu_known;
    gtk_tree_model_get(model, iter, C_IO_KNOWN, &io_known, C_GPU_KNOWN, &gpu_known, -1);
    GValue value = G_VALUE_INIT;
    gtk_tree_model_get_value(model, iter, column, &value);
    switch (format) {
    case F_TEXT: text = g_value_dup_string(&value); if (!text || !*text) { g_free(text); text = g_strdup("–"); dim = TRUE; } break;
    case F_INT: text = g_strdup_printf("%d", g_value_get_int(&value)); break;
    case F_PERCENT: text = g_strdup_printf("%.1f", g_value_get_double(&value)); break;
    case F_BYTES: text = format_bytes(g_value_get_uint64(&value)); dim = g_value_get_uint64(&value) == 0; break;
    case F_DURATION: text = format_duration(g_value_get_double(&value)); break;
    case F_BYTES_IO:
        if (io_known) { text = format_bytes(g_value_get_uint64(&value)); dim = g_value_get_uint64(&value) == 0; }
        else { text = g_strdup("–"); dim = TRUE; }
        break;
    case F_RATE_IO: case F_RATE:
        if (format == F_RATE || io_known) {
            double v = g_value_get_double(&value);
            text = v < 1 ? g_strdup("0") : format_rate(v);
            dim = v < 1;
        } else { text = g_strdup("–"); dim = TRUE; }
        break;
    case F_GPU_PERCENT:
        text = gpu_known ? g_strdup_printf("%.0f", g_value_get_double(&value)) : g_strdup("–");
        dim = !gpu_known || g_value_get_double(&value) < 0.5;
        break;
    case F_GPU_BYTES:
        text = gpu_known && g_value_get_uint64(&value) ? format_bytes(g_value_get_uint64(&value)) : g_strdup("–");
        dim = !gpu_known || g_value_get_uint64(&value) == 0;
        break;
    case F_SOCKETS: {
        int n = g_value_get_int(&value);
        text = n < 0 ? g_strdup("–") : g_strdup_printf("%d", n);
        dim = n <= 0;
        break;
    }
    }
    g_value_unset(&value);
    g_object_set(cell, "text", text, "foreground-rgba", NULL, NULL);
    if (dim) {
        GdkRGBA muted;
        gdk_rgba_parse(&muted, desktop_is_dark() ? "#7c7c82" : "#9a9aa0");
        g_object_set(cell, "foreground-rgba", &muted, NULL);
    }
}

static gboolean row_visible(GtkTreeModel *model, GtkTreeIter *iter, gpointer data) {
    Win *w = data;
    guint uid;
    gboolean kernel, gpu_known;
    int sockets;
    guint64 gpu_mem;
    double gpu;
    g_autofree char *search = NULL;
    GIcon *icon = NULL;
    gtk_tree_model_get(model, iter, C_UID, &uid, C_KERNEL, &kernel, C_SOCKETS, &sockets, C_GPU_MEM, &gpu_mem,
                       C_GPU, &gpu, C_GPU_KNOWN, &gpu_known, C_SEARCH, &search, C_ICON, &icon, -1);
    gboolean app = icon != NULL;
    g_clear_object(&icon);
    if (!search) return FALSE;
    if (g_str_equal(w->view_mode, "mine") && uid != getuid()) return FALSE;
    if (g_str_equal(w->view_mode, "others") && (uid == getuid() || uid == 0 || kernel)) return FALSE;
    if (g_str_equal(w->view_mode, "system") && !(uid == 0 || kernel || uid < 1000)) return FALSE;
    if (g_str_equal(w->view_mode, "apps") && !app) return FALSE;
    if (w->tab == TAB_GPU && gpu_known && gpu_mem == 0 && gpu < 0.5) return FALSE;
    if (w->tab == TAB_NETWORK && sockets <= 0) return FALSE;
    const char *needle = gtk_entry_get_text(GTK_ENTRY(w->search));
    if (needle && *needle) {
        g_autofree char *lower = g_utf8_casefold(needle, -1);
        if (!strstr(search, lower)) return FALSE;
    }
    return TRUE;
}

/* What a row shows now; rows whose figures did not change are not touched, which keeps the sorted table cheap. */
typedef struct {
    GtkTreeIter iter;
    guint64 start_ticks, cpu_ticks, rss, shared, swap, read_total, write_total, gpu_mem;
    double cpu, read_rate, write_rate, gpu;
    int threads, sockets, nice;
    char state;
    gboolean io_known, gpu_known;
    char *ports;
} Row;

static void row_free(gpointer data) {
    Row *r = data;
    g_free(r->ports);
    g_free(r);
}

static gboolean row_same(const Row *r, const Proc *p) {
    return r->cpu_ticks == p->cpu_ticks && r->cpu == p->cpu && r->rss == p->rss && r->shared == p->shared &&
           r->swap == p->swap && r->read_total == p->read_total && r->write_total == p->write_total &&
           r->read_rate == p->read_rate && r->write_rate == p->write_rate && r->gpu == p->gpu &&
           r->gpu_mem == p->gpu_mem && r->threads == p->threads && r->sockets == p->sockets && r->nice == p->nice &&
           r->state == p->state && r->io_known == p->io_known && r->gpu_known == p->gpu_known &&
           g_strcmp0(r->ports, p->ports) == 0;
}

static void update_row(Win *w, Row *r, Proc *p, gboolean fresh) {
    if (fresh) {
        g_autofree char *pid = g_strdup_printf("%d", p->pid);
        /* Search looks at names, not whole command lines: a path that merely mentions a word is no match. */
        g_autofree char *joined = g_strjoin(" ", p->name, p->exe ? p->exe : "", sample_user_name(p->uid), pid, NULL);
        g_autofree char *search = g_utf8_casefold(joined, -1);
        gtk_list_store_set(w->store, &r->iter, C_PID, p->pid, C_ICON, icon_for(w, p), C_NAME, p->name,
                           C_USER, sample_user_name(p->uid), C_COMMAND, p->command, C_UID, p->uid,
                           C_KERNEL, p->kernel, C_SEARCH, search, -1);
        r->start_ticks = p->start_ticks;
    } else if (row_same(r, p)) {
        return;
    }
    double seconds = (double)p->cpu_ticks / sample_ticks_per_second();
    char state[2] = {p->state, 0};
    gtk_list_store_set(w->store, &r->iter, C_CPU, p->cpu, C_TIME, seconds, C_THREADS, p->threads, C_MEM, p->rss,
                       C_SHARED, p->shared, C_SWAP, p->swap, C_READ, p->read_rate, C_WRITE, p->write_rate,
                       C_READ_TOTAL, p->read_total, C_WRITE_TOTAL, p->write_total, C_GPU, p->gpu,
                       C_GPU_MEM, p->gpu_mem, C_SOCKETS, p->sockets, C_PORTS, p->ports, C_IO_KNOWN, p->io_known,
                       C_GPU_KNOWN, p->gpu_known, C_NICE, p->nice, C_STATE, state, -1);
    r->cpu_ticks = p->cpu_ticks; r->cpu = p->cpu; r->rss = p->rss; r->shared = p->shared; r->swap = p->swap;
    r->read_total = p->read_total; r->write_total = p->write_total; r->read_rate = p->read_rate;
    r->write_rate = p->write_rate; r->gpu = p->gpu; r->gpu_mem = p->gpu_mem; r->threads = p->threads;
    r->sockets = p->sockets; r->nice = p->nice; r->state = p->state; r->io_known = p->io_known;
    r->gpu_known = p->gpu_known;
    g_free(r->ports);
    r->ports = g_strdup(p->ports);
}

static void update_table(Win *w) {
    GHashTable *procs = sample_processes();
    /* Remove ended processes. */
    GHashTableIter it;
    gpointer key, value;
    g_hash_table_iter_init(&it, w->rows);
    while (g_hash_table_iter_next(&it, &key, &value)) {
        if (!g_hash_table_contains(procs, key)) {
            gtk_list_store_remove(w->store, &((Row *)value)->iter);
            g_hash_table_iter_remove(&it);
        }
    }
    g_hash_table_iter_init(&it, procs);
    while (g_hash_table_iter_next(&it, &key, &value)) {
        Proc *p = value;
        Row *r = g_hash_table_lookup(w->rows, key);
        /* A reused pid is a new process: its name and command line are new too. */
        gboolean fresh = r == NULL || r->start_ticks != p->start_ticks;
        if (!r) {
            r = g_new0(Row, 1);
            gtk_list_store_append(w->store, &r->iter);
            g_hash_table_insert(w->rows, key, r);
        }
        update_row(w, r, p, fresh);
    }
    gboolean any = gtk_tree_model_iter_n_children(w->sort, NULL) > 0;
    gtk_widget_set_visible(w->empty, !any);
    gtk_widget_set_visible(w->scroll, any);
}

static int selected_pid(Win *w) {
    GtkTreeModel *model;
    GtkTreeIter iter;
    int pid = 0;
    if (gtk_tree_selection_get_selected(gtk_tree_view_get_selection(w->view), &model, &iter))
        gtk_tree_model_get(model, &iter, C_PID, &pid, -1);
    return pid;
}

static void selection_changed(GtkTreeSelection *s, gpointer data) {
    (void)s;
    Win *w = data;
    int pid = selected_pid(w);
    Proc *p = pid ? g_hash_table_lookup(sample_processes(), GINT_TO_POINTER(pid)) : NULL;
    gtk_widget_set_sensitive(w->stop, p && !p->kernel);
    gtk_widget_set_sensitive(w->info, pid != 0);
}

/* ---- Ending processes ---- */

static void signal_done(GObject *source, GAsyncResult *result, gpointer data) {
    g_autoptr(GError) error = NULL;
    GtkWindow *parent = data;
    if (!g_subprocess_wait_check_finish(G_SUBPROCESS(source), result, &error) &&
        !g_error_matches(error, G_SPAWN_EXIT_ERROR, 126)) { /* 126: the person cancelled the password prompt */
        GtkWidget *d = gtk_message_dialog_new(parent, GTK_DIALOG_MODAL, GTK_MESSAGE_WARNING, GTK_BUTTONS_CLOSE,
                                              "The process could not be ended");
        gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(d), "%s", error->message);
        g_signal_connect(d, "response", G_CALLBACK(gtk_widget_destroy), NULL);
        gtk_widget_show(d);
    }
    g_object_unref(parent);
}

static void send_signal(GtkWindow *parent, int pid, int sig) {
    if (kill(pid, sig) == 0) return;
    if (errno == ESRCH) return;
    /* Another user's process: ask polkit for permission, through pkexec. */
    g_autofree char *spid = g_strdup_printf("%d", pid);
    const char *name = sig == SIGKILL ? "KILL" : sig == SIGSTOP ? "STOP" : sig == SIGCONT ? "CONT" : "TERM";
    g_autoptr(GError) error = NULL;
    GSubprocess *proc = g_subprocess_new(G_SUBPROCESS_FLAGS_NONE, &error, "pkexec", "/usr/bin/kill", "-s", name,
                                         spid, NULL);
    if (!proc) {
        GtkWidget *d = gtk_message_dialog_new(parent, GTK_DIALOG_MODAL, GTK_MESSAGE_WARNING, GTK_BUTTONS_CLOSE,
                                              "You are not allowed to end this process");
        gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(d), "%s", error->message);
        g_signal_connect(d, "response", G_CALLBACK(gtk_widget_destroy), NULL);
        gtk_widget_show(d);
        return;
    }
    g_subprocess_wait_check_async(proc, NULL, signal_done, g_object_ref(parent));
    g_object_unref(proc);
}

enum { RESPONSE_QUIT = 1, RESPONSE_FORCE = 2 };

typedef struct { GtkWindow *parent; int pid; guint64 start; } QuitRequest;

static void quit_response(GtkDialog *dialog, int response, gpointer data) {
    QuitRequest *q = data;
    Proc *p = g_hash_table_lookup(sample_processes(), GINT_TO_POINTER(q->pid));
    /* Only signal the same process that was asked about, not a new one that took its pid. */
    if (p && p->start_ticks == q->start && (response == RESPONSE_QUIT || response == RESPONSE_FORCE))
        send_signal(q->parent, q->pid, response == RESPONSE_FORCE ? SIGKILL : SIGTERM);
    gtk_widget_destroy(GTK_WIDGET(dialog));
    g_free(q);
}

static void ask_quit(GtkWindow *parent, int pid, gboolean force) {
    Proc *p = g_hash_table_lookup(sample_processes(), GINT_TO_POINTER(pid));
    if (!p || p->kernel) return;
    QuitRequest *q = g_new(QuitRequest, 1);
    q->parent = parent; q->pid = pid; q->start = p->start_ticks;
    if (force) { quit_response(NULL, RESPONSE_FORCE, q); return; }
    GtkWidget *d = gtk_message_dialog_new(parent, GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
                                          GTK_MESSAGE_QUESTION, GTK_BUTTONS_NONE, "Quit “%s”?", p->name);
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(d),
        "Quit asks the process to end, so it can save its work first. Force Quit ends it at once; anything it "
        "has not saved is lost.");
    gtk_dialog_add_button(GTK_DIALOG(d), "Cancel", GTK_RESPONSE_CANCEL);
    GtkWidget *force_button = gtk_dialog_add_button(GTK_DIALOG(d), "Force Quit", RESPONSE_FORCE);
    gtk_style_context_add_class(gtk_widget_get_style_context(force_button), "destructive-action");
    GtkWidget *quit_button = gtk_dialog_add_button(GTK_DIALOG(d), "Quit", RESPONSE_QUIT);
    gtk_style_context_add_class(gtk_widget_get_style_context(quit_button), "suggested-action");
    gtk_dialog_set_default_response(GTK_DIALOG(d), RESPONSE_QUIT);
    gtk_style_context_add_class(gtk_widget_get_style_context(d), "stillo-monitor");
    g_signal_connect(d, "response", G_CALLBACK(quit_response), q);
    gtk_widget_show(d);
}

/* ---- The info window ---- */

static const char *const info_keys[] = {
    "Process ID", "Parent", "User", "State", "Started", "% CPU", "CPU Time", "Threads", "Memory", "Shared memory",
    "Swap", "Priority", "GPU memory", "Data read", "Data written", "Listening on"};

static const char *state_name(char s) {
    switch (s) {
    case 'R': return "Running";
    case 'S': return "Sleeping";
    case 'D': return "Waiting for a disk";
    case 'T': return "Paused";
    case 't': return "Being traced";
    case 'Z': return "Ended (zombie)";
    case 'I': return "Idle";
    default: return "Unknown";
    }
}

static void info_update(Info *info) {
    Proc *p = g_hash_table_lookup(sample_processes(), GINT_TO_POINTER(info->pid));
    if (!p || p->start_ticks != info->start_ticks) {
        if (!info->ended) {
            info->ended = TRUE;
            gtk_label_set_text(GTK_LABEL(info->values[3]), "Ended");
            gtk_widget_set_sensitive(info->quit, FALSE);
            gtk_widget_set_sensitive(info->force, FALSE);
        }
        return;
    }
    GtkWidget **v = info->values;
    set_label(v[0], g_strdup_printf("%d", p->pid));
    Proc *parent = g_hash_table_lookup(sample_processes(), GINT_TO_POINTER(p->ppid));
    set_label(v[1], parent ? g_strdup_printf("%s (%d)", parent->name, p->ppid) : g_strdup_printf("%d", p->ppid));
    set_label(v[2], g_strdup(sample_user_name(p->uid)));
    set_label(v[3], g_strdup(state_name(p->state)));
    g_autoptr(GDateTime) started = g_date_time_new_from_unix_local(
        (gint64)(sample_boot_time() + p->start_ticks / sample_ticks_per_second()));
    set_label(v[4], started ? g_date_time_format(started, "%x %X") : g_strdup("–"));
    set_label(v[5], g_strdup_printf("%.1f", p->cpu));
    set_label(v[6], format_duration((double)p->cpu_ticks / sample_ticks_per_second()));
    set_label(v[7], g_strdup_printf("%d", p->threads));
    set_label(v[8], format_bytes(p->rss));
    set_label(v[9], format_bytes(p->shared));
    set_label(v[10], format_bytes(p->swap));
    set_label(v[11], g_strdup_printf("%d%s", p->nice, p->nice < 0 ? " (higher)" : p->nice > 0 ? " (lower)" : " (normal)"));
    set_label(v[12], p->gpu_known && p->gpu_mem ? format_bytes(p->gpu_mem) : g_strdup("–"));
    set_label(v[13], p->io_known ? format_bytes(p->read_total) : g_strdup("Not visible to you"));
    set_label(v[14], p->io_known ? format_bytes(p->write_total) : g_strdup("Not visible to you"));
    set_label(v[15], p->ports ? g_strdup(p->ports) : g_strdup(p->sockets < 0 ? "–" : "Nothing"));
}

static void info_destroyed(GtkWidget *widget, gpointer data) {
    (void)widget;
    Info *info = data;
    info->win->infos = g_slist_remove(info->win->infos, info);
    g_free(info);
}

static void info_quit(GtkButton *b, gpointer data) {
    Info *info = data;
    ask_quit(GTK_WINDOW(info->window), info->pid, GPOINTER_TO_INT(g_object_get_data(G_OBJECT(b), "force")));
}

static void open_info(Win *w, int pid) {
    for (GSList *l = w->infos; l; l = l->next) {
        Info *existing = l->data;
        if (existing->pid == pid && !existing->ended) { gtk_window_present(GTK_WINDOW(existing->window)); return; }
    }
    Proc *p = g_hash_table_lookup(sample_processes(), GINT_TO_POINTER(pid));
    if (!p) return;
    Info *info = g_new0(Info, 1);
    info->win = w;
    info->pid = pid;
    info->start_ticks = p->start_ticks;
    info->window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_transient_for(GTK_WINDOW(info->window), GTK_WINDOW(w->window));
    gtk_window_set_default_size(GTK_WINDOW(info->window), 460, -1);
    GtkStyleContext *style = gtk_widget_get_style_context(info->window);
    gtk_style_context_add_class(style, "stillo-monitor");
    gtk_style_context_add_class(style, "sm-info");
    GtkWidget *header = gtk_header_bar_new();
    gtk_header_bar_set_show_close_button(GTK_HEADER_BAR(header), TRUE);
    gtk_header_bar_set_title(GTK_HEADER_BAR(header), p->name);
    gtk_style_context_add_class(gtk_widget_get_style_context(header), "sm-bar");
    gtk_window_set_titlebar(GTK_WINDOW(info->window), header);

    GtkWidget *body = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
    gtk_style_context_add_class(gtk_widget_get_style_context(body), "sm-info-body");
    GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    GIcon *icon = icon_for(w, p);
    GtkWidget *image = icon ? gtk_image_new_from_gicon(icon, GTK_ICON_SIZE_DIALOG)
                            : gtk_image_new_from_icon_name("application-x-executable", GTK_ICON_SIZE_DIALOG);
    gtk_box_pack_start(GTK_BOX(top), image, FALSE, FALSE, 0);
    info->name = label_new(p->name, "sm-info-name", 0);
    gtk_label_set_ellipsize(GTK_LABEL(info->name), PANGO_ELLIPSIZE_END);
    gtk_box_pack_start(GTK_BOX(top), info->name, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(body), top, FALSE, FALSE, 0);

    GtkWidget *grid = stat_grid();
    for (guint i = 0; i < G_N_ELEMENTS(info_keys); i++) {
        info->values[i] = stat_row(grid, (int)i, info_keys[i], NULL);
        gtk_label_set_selectable(GTK_LABEL(info->values[i]), TRUE);
        gtk_label_set_ellipsize(GTK_LABEL(info->values[i]), PANGO_ELLIPSIZE_MIDDLE);
    }
    GtkWidget *card = card_new(NULL, NULL);
    gtk_box_pack_start(GTK_BOX(card), grid, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(body), card, FALSE, FALSE, 0);

    gtk_box_pack_start(GTK_BOX(body), label_new("Command", "sm-card-title", 0), FALSE, FALSE, 0);
    info->command = label_new(p->command, "sm-command", 0);
    gtk_label_set_line_wrap(GTK_LABEL(info->command), TRUE);
    gtk_label_set_line_wrap_mode(GTK_LABEL(info->command), PANGO_WRAP_WORD_CHAR);
    gtk_label_set_selectable(GTK_LABEL(info->command), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(info->command), 60);
    gtk_box_pack_start(GTK_BOX(body), info->command, FALSE, FALSE, 0);

    GtkWidget *buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_halign(buttons, GTK_ALIGN_END);
    info->force = gtk_button_new_with_label("Force Quit");
    g_object_set_data(G_OBJECT(info->force), "force", GINT_TO_POINTER(1));
    info->quit = gtk_button_new_with_label("Quit…");
    g_signal_connect(info->force, "clicked", G_CALLBACK(info_quit), info);
    g_signal_connect(info->quit, "clicked", G_CALLBACK(info_quit), info);
    gtk_widget_set_sensitive(info->quit, !p->kernel);
    gtk_widget_set_sensitive(info->force, !p->kernel);
    gtk_box_pack_start(GTK_BOX(buttons), info->force, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(buttons), info->quit, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(body), buttons, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(info->window), body);
    g_signal_connect(info->window, "destroy", G_CALLBACK(info_destroyed), info);
    w->infos = g_slist_prepend(w->infos, info);
    info_update(info);
    gtk_widget_show_all(info->window);
    gtk_window_set_focus(GTK_WINDOW(info->window), info->quit);
}

/* ---- Right-click menu and keys ---- */

typedef struct { Win *w; int pid; } MenuTarget;

static void menu_info(GtkMenuItem *i, gpointer d) { (void)i; MenuTarget *t = d; open_info(t->w, t->pid); }
static void menu_quit(GtkMenuItem *i, gpointer d) { (void)i; MenuTarget *t = d; ask_quit(GTK_WINDOW(t->w->window), t->pid, FALSE); }
static void menu_force(GtkMenuItem *i, gpointer d) { (void)i; MenuTarget *t = d; ask_quit(GTK_WINDOW(t->w->window), t->pid, TRUE); }
static void menu_pause(GtkMenuItem *i, gpointer d) {
    MenuTarget *t = d;
    send_signal(GTK_WINDOW(t->w->window), t->pid, GPOINTER_TO_INT(g_object_get_data(G_OBJECT(i), "signal")));
}
static void menu_copy(GtkMenuItem *i, gpointer d) {
    MenuTarget *t = d;
    Proc *p = g_hash_table_lookup(sample_processes(), GINT_TO_POINTER(t->pid));
    if (!p) return;
    g_autofree char *pid = g_strdup_printf("%d", p->pid);
    const char *text = g_object_get_data(G_OBJECT(i), "pid") ? pid : p->command;
    gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), text, -1);
}

static GtkWidget *menu_item(GtkWidget *menu, const char *label, GCallback cb, MenuTarget *t, gboolean on) {
    GtkWidget *item = gtk_menu_item_new_with_mnemonic(label);
    g_signal_connect(item, "activate", cb, t);
    gtk_widget_set_sensitive(item, on);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
    return item;
}

static gboolean view_pressed(GtkWidget *widget, GdkEventButton *e, gpointer data) {
    Win *w = data;
    if (e->type != GDK_BUTTON_PRESS || e->button != GDK_BUTTON_SECONDARY) return FALSE;
    GtkTreePath *path;
    if (!gtk_tree_view_get_path_at_pos(GTK_TREE_VIEW(widget), (int)e->x, (int)e->y, &path, NULL, NULL, NULL))
        return FALSE;
    gtk_tree_selection_select_path(gtk_tree_view_get_selection(w->view), path);
    gtk_tree_path_free(path);
    int pid = selected_pid(w);
    Proc *p = g_hash_table_lookup(sample_processes(), GINT_TO_POINTER(pid));
    if (!p) return TRUE;
    MenuTarget *t = g_new(MenuTarget, 1);
    t->w = w; t->pid = pid;
    GtkWidget *menu = gtk_menu_new();
    g_object_set_data_full(G_OBJECT(menu), "target", t, g_free);
    menu_item(menu, "Get _Info", G_CALLBACK(menu_info), t, TRUE);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
    menu_item(menu, "_Quit…", G_CALLBACK(menu_quit), t, !p->kernel);
    menu_item(menu, "_Force Quit", G_CALLBACK(menu_force), t, !p->kernel);
    gboolean paused = p->state == 'T';
    GtkWidget *pause = menu_item(menu, paused ? "_Resume" : "_Pause", G_CALLBACK(menu_pause), t, !p->kernel);
    g_object_set_data(G_OBJECT(pause), "signal", GINT_TO_POINTER(paused ? SIGCONT : SIGSTOP));
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
    menu_item(menu, "Copy _Command Line", G_CALLBACK(menu_copy), t, TRUE);
    GtkWidget *copy_pid = menu_item(menu, "Copy Process _ID", G_CALLBACK(menu_copy), t, TRUE);
    g_object_set_data(G_OBJECT(copy_pid), "pid", GINT_TO_POINTER(1));
    gtk_widget_show_all(menu);
    g_signal_connect(menu, "deactivate", G_CALLBACK(gtk_widget_destroy), NULL);
    gtk_menu_popup_at_pointer(GTK_MENU(menu), (GdkEvent *)e);
    return TRUE;
}

static void row_activated(GtkTreeView *view, GtkTreePath *path, GtkTreeViewColumn *col, gpointer data) {
    (void)view; (void)path; (void)col;
    Win *w = data;
    int pid = selected_pid(w);
    if (pid) open_info(w, pid);
}

static void stop_clicked(GtkButton *b, gpointer data) {
    (void)b;
    Win *w = data;
    int pid = selected_pid(w);
    if (pid) ask_quit(GTK_WINDOW(w->window), pid, FALSE);
}

static void info_clicked(GtkButton *b, gpointer data) {
    (void)b;
    Win *w = data;
    int pid = selected_pid(w);
    if (pid) open_info(w, pid);
}

static gboolean key_pressed(GtkWidget *widget, GdkEventKey *e, gpointer data) {
    Win *w = data;
    GdkModifierType mods = e->state & gtk_accelerator_get_default_mod_mask();
    if (mods == GDK_CONTROL_MASK) {
        if (e->keyval >= GDK_KEY_1 && e->keyval < GDK_KEY_1 + TABS) {
            monitor_window_select_tab(widget, (Tab)(e->keyval - GDK_KEY_1));
            return TRUE;
        }
        switch (e->keyval) {
        case GDK_KEY_f: gtk_widget_grab_focus(w->search); return TRUE;
        case GDK_KEY_i: info_clicked(NULL, w); return TRUE;
        case GDK_KEY_q: case GDK_KEY_w: gtk_widget_destroy(w->window); return TRUE;
        }
    }
    if (!gtk_widget_has_focus(w->search)) {
        if (mods == 0 && e->keyval == GDK_KEY_Delete) { stop_clicked(NULL, w); return TRUE; }
        if (mods == GDK_SHIFT_MASK && e->keyval == GDK_KEY_Delete) {
            int pid = selected_pid(w);
            if (pid) ask_quit(GTK_WINDOW(w->window), pid, TRUE);
            return TRUE;
        }
        /* Typing anywhere searches. */
        if (gtk_search_entry_handle_event(GTK_SEARCH_ENTRY(w->search), (GdkEvent *)e)) {
            gtk_widget_grab_focus(w->search);
            gtk_editable_set_position(GTK_EDITABLE(w->search), -1);
            return TRUE;
        }
    } else if (e->keyval == GDK_KEY_Escape) {
        gtk_entry_set_text(GTK_ENTRY(w->search), "");
        gtk_widget_grab_focus(GTK_WIDGET(w->view));
        return TRUE;
    }
    return FALSE;
}

static void search_changed(GtkSearchEntry *e, gpointer data) {
    (void)e;
    Win *w = data;
    gtk_tree_model_filter_refilter(GTK_TREE_MODEL_FILTER(w->filter));
    gboolean any = gtk_tree_model_iter_n_children(w->sort, NULL) > 0;
    gtk_widget_set_visible(w->empty, !any);
    gtk_widget_set_visible(w->scroll, any);
}

/* ---- Tabs and the view menu ---- */

static void sort_changed(GtkTreeSortable *sortable, gpointer data) {
    Win *w = data;
    if (w->switching) return;
    gtk_tree_sortable_get_sort_column_id(sortable, &w->sort_column[w->tab], &w->sort_order[w->tab]);
}

static void apply_tab(Win *w) {
    w->switching = TRUE;
    for (guint i = 0; i < G_N_ELEMENTS(table); i++)
        gtk_tree_view_column_set_visible(w->columns[i], (table[i].tabs & ON(w->tab)) != 0);
    gtk_tree_sortable_set_sort_column_id(GTK_TREE_SORTABLE(w->sort), w->sort_column[w->tab], w->sort_order[w->tab]);
    gtk_stack_set_visible_child_name(GTK_STACK(w->stack), tab_names[w->tab]);
    gtk_tree_model_filter_refilter(GTK_TREE_MODEL_FILTER(w->filter));
    w->switching = FALSE;
    if (monitor_prefs) g_settings_set_string(monitor_prefs, "tab", tab_names[w->tab]);
    /* Show the new tab's figures from the last sample; the next one comes on the clock. (Sampling here would
     * measure rates over a few milliseconds.) */
    refresh(w, w->timer == 0);
}

static void tab_toggled(GtkToggleButton *b, gpointer data) {
    Win *w = data;
    if (!gtk_toggle_button_get_active(b)) return;
    w->tab = (Tab)GPOINTER_TO_INT(g_object_get_data(G_OBJECT(b), "tab"));
    apply_tab(w);
}

void monitor_window_select_tab(GtkWidget *window, Tab tab) {
    Win *w = g_object_get_data(G_OBJECT(window), "win");
    if (w && tab < TABS) gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(w->tabs[tab]), TRUE);
}

static const struct { const char *id, *title; } views[] = {
    {"all", "All Processes"}, {"mine", "My Processes"}, {"apps", "Apps"},
    {"system", "System Processes"}, {"others", "Other Users’ Processes"}};

static void set_view(Win *w, const char *id) {
    g_free(w->view_mode);
    w->view_mode = g_strdup(id);
    for (guint i = 0; i < G_N_ELEMENTS(views); i++)
        if (g_str_equal(views[i].id, id)) gtk_label_set_text(GTK_LABEL(w->subtitle), views[i].title);
    gtk_tree_model_filter_refilter(GTK_TREE_MODEL_FILTER(w->filter));
    if (monitor_prefs) g_settings_set_string(monitor_prefs, "view", id);
}

static void view_action(GSimpleAction *a, GVariant *value, gpointer data) {
    g_simple_action_set_state(a, value);
    set_view(data, g_variant_get_string(value, NULL));
}

static void schedule(Win *w);

static void interval_action(GSimpleAction *a, GVariant *value, gpointer data) {
    g_simple_action_set_state(a, value);
    if (monitor_prefs) g_settings_set_int(monitor_prefs, "interval", atoi(g_variant_get_string(value, NULL)));
    schedule(data);
}

/* ---- The panels ---- */

static GtkWidget *panel_box(void) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_style_context_add_class(gtk_widget_get_style_context(box), "sm-panel");
    gtk_widget_set_size_request(box, -1, 196);
    return box;
}

static GtkWidget *graph_card(const char *title, GtkWidget *graph, GtkWidget **detail) {
    GtkWidget *card = card_new(title, detail);
    gtk_widget_set_hexpand(card, TRUE);
    gtk_box_pack_start(GTK_BOX(card), graph, TRUE, TRUE, 0);
    return card;
}

static GtkWidget *build_cpu(Win *w) {
    GdkRGBA accent, second;
    style_colors(&accent, &second, NULL, NULL);
    GtkWidget *box = panel_box();
    GtkWidget *load = card_new("Load", NULL);
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 16);
    w->cpu_ring = ring_new();
    gtk_box_pack_start(GTK_BOX(row), w->cpu_ring, FALSE, FALSE, 0);
    GtkWidget *grid = stat_grid();
    gtk_widget_set_valign(grid, GTK_ALIGN_CENTER);
    w->cpu_user = stat_row(grid, 0, "User", "first");
    w->cpu_system = stat_row(grid, 1, "System", "second");
    w->cpu_idle = stat_row(grid, 2, "Idle", NULL);
    gtk_box_pack_start(GTK_BOX(row), grid, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(load), row, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(box), load, FALSE, FALSE, 0);

    w->cpu_graph = graph_new(GRAPH_STACKED, TRUE, 2);
    graph_set_colors(w->cpu_graph, &accent, &second);
    graph_set_format(w->cpu_graph, fmt_percent);
    gtk_box_pack_start(GTK_BOX(box), graph_card("CPU Load", w->cpu_graph, NULL), TRUE, TRUE, 0);

    w->cpu_bars = bars_new();
    GtkWidget *cores = card_new("Processors", &w->cpu_model);
    gtk_box_pack_start(GTK_BOX(cores), w->cpu_bars, TRUE, TRUE, 0);
    gtk_widget_set_size_request(cores, 230, -1);
    gtk_box_pack_start(GTK_BOX(box), cores, FALSE, FALSE, 0);

    GtkWidget *more = card_new("System", NULL);
    grid = stat_grid();
    w->cpu_processes = stat_row(grid, 0, "Processes", NULL);
    w->cpu_threads = stat_row(grid, 1, "Threads", NULL);
    w->cpu_load = stat_row(grid, 2, "Load average", NULL);
    w->cpu_speed = stat_row(grid, 3, "Speed", NULL);
    w->cpu_temp = stat_row(grid, 4, "Temperature", NULL);
    w->cpu_uptime = stat_row(grid, 5, "Up for", NULL);
    gtk_box_pack_start(GTK_BOX(more), grid, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(box), more, FALSE, FALSE, 0);
    return box;
}

static GtkWidget *build_memory(Win *w) {
    GdkRGBA accent;
    style_colors(&accent, NULL, NULL, NULL);
    GtkWidget *box = panel_box();
    GtkWidget *ring_card = card_new("Memory Used", NULL);
    w->mem_ring = ring_new();
    gtk_box_pack_start(GTK_BOX(ring_card), w->mem_ring, TRUE, TRUE, 0);
    w->mem_state = label_new("", "sm-state", 0.5);
    gtk_widget_set_halign(w->mem_state, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(ring_card), w->mem_state, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), ring_card, FALSE, FALSE, 0);

    w->mem_graph = graph_new(GRAPH_OVERLAY, TRUE, 1);
    graph_set_colors(w->mem_graph, &accent, NULL);
    graph_set_format(w->mem_graph, fmt_percent);
    gtk_box_pack_start(GTK_BOX(box), graph_card("Memory Pressure", w->mem_graph, NULL), TRUE, TRUE, 0);

    GtkWidget *card = card_new("Memory", NULL);
    GtkWidget *grid = stat_grid();
    w->mem_physical = stat_row(grid, 0, "Physical memory", NULL);
    w->mem_used = stat_row(grid, 1, "Memory used", NULL);
    w->mem_cached = stat_row(grid, 2, "Cached files", NULL);
    w->mem_swap = stat_row(grid, 3, "Swap used", NULL);
    gtk_box_pack_start(GTK_BOX(card), grid, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(box), card, FALSE, FALSE, 0);

    card = card_new("Used By", NULL);
    grid = stat_grid();
    w->mem_app = stat_row(grid, 0, "Apps", "first");
    w->mem_kernel = stat_row(grid, 1, "Kernel", "second");
    w->mem_shared = stat_row(grid, 2, "Shared", NULL);
    w->mem_compressed = stat_row(grid, 3, "Compressed", NULL);
    gtk_box_pack_start(GTK_BOX(card), grid, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(box), card, FALSE, FALSE, 0);
    return box;
}

static GtkWidget *build_gpu(Win *w) {
    GdkRGBA accent, second;
    style_colors(&accent, &second, NULL, NULL);
    GtkWidget *box = panel_box();
    System *s = sample_system();
    if (!s->gpu.present) {
        GtkWidget *none = label_new("No graphics card found that reports its use.", "sm-empty", 0.5);
        gtk_box_pack_start(GTK_BOX(box), none, TRUE, TRUE, 0);
        return box;
    }
    GtkWidget *card = card_new("Graphics", NULL);
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 14);
    w->gpu_ring = ring_new();
    gtk_box_pack_start(GTK_BOX(row), w->gpu_ring, FALSE, FALSE, 0);
    GtkWidget *names = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_widget_set_valign(names, GTK_ALIGN_CENTER);
    w->gpu_name = label_new(s->gpu.name, "sm-value", 0);
    gtk_label_set_max_width_chars(GTK_LABEL(w->gpu_name), 18);
    gtk_label_set_line_wrap(GTK_LABEL(w->gpu_name), TRUE);
    w->gpu_driver = label_new(s->gpu.driver, "sm-key", 0);
    w->gpu_vram = label_new("", "sm-key", 0);
    gtk_box_pack_start(GTK_BOX(names), w->gpu_name, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(names), w->gpu_driver, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(names), w->gpu_vram, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), names, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(card), row, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(box), card, FALSE, FALSE, 0);

    w->gpu_graph = graph_new(GRAPH_OVERLAY, TRUE, 1);
    graph_set_colors(w->gpu_graph, &accent, NULL);
    graph_set_format(w->gpu_graph, fmt_percent);
    gtk_box_pack_start(GTK_BOX(box), graph_card("GPU Usage", w->gpu_graph, NULL), TRUE, TRUE, 0);
    w->gpu_vram_graph = graph_new(GRAPH_OVERLAY, TRUE, 1);
    graph_set_colors(w->gpu_vram_graph, &second, NULL);
    graph_set_format(w->gpu_vram_graph, fmt_percent);
    gtk_box_pack_start(GTK_BOX(box), graph_card("Video Memory", w->gpu_vram_graph, NULL), TRUE, TRUE, 0);

    card = card_new("Sensors", NULL);
    GtkWidget *grid = stat_grid();
    w->gpu_temp = stat_row(grid, 0, "Temperature", NULL);
    w->gpu_power = stat_row(grid, 1, "Power", NULL);
    w->gpu_clock = stat_row(grid, 2, "Graphics clock", NULL);
    w->gpu_mem_clock = stat_row(grid, 3, "Memory clock", NULL);
    w->gpu_fan = stat_row(grid, 4, "Fan", NULL);
    w->gpu_codec = stat_row(grid, 5, "Video encode / decode", NULL);
    gtk_box_pack_start(GTK_BOX(card), grid, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(box), card, FALSE, FALSE, 0);
    return box;
}

static GtkWidget *build_disk(Win *w) {
    GdkRGBA accent, second;
    style_colors(&accent, &second, NULL, NULL);
    GtkWidget *box = panel_box();
    GtkWidget *card = card_new("Operations", NULL);
    GtkWidget *grid = stat_grid();
    w->disk_reads = stat_row(grid, 0, "Reads in", "first");
    w->disk_writes = stat_row(grid, 1, "Writes out", "second");
    w->disk_reads_rate = stat_row(grid, 2, "Reads in/sec", NULL);
    w->disk_writes_rate = stat_row(grid, 3, "Writes out/sec", NULL);
    gtk_box_pack_start(GTK_BOX(card), grid, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(box), card, FALSE, FALSE, 0);

    w->disk_graph = graph_new(GRAPH_MIRROR, FALSE, 2);
    graph_set_colors(w->disk_graph, &accent, &second);
    graph_set_format(w->disk_graph, fmt_rate);
    gtk_box_pack_start(GTK_BOX(box), graph_card("Data", w->disk_graph, NULL), TRUE, TRUE, 0);

    card = card_new("Data", NULL);
    grid = stat_grid();
    w->disk_read = stat_row(grid, 0, "Data read", "first");
    w->disk_written = stat_row(grid, 1, "Data written", "second");
    w->disk_read_rate = stat_row(grid, 2, "Data read/sec", NULL);
    w->disk_write_rate = stat_row(grid, 3, "Data written/sec", NULL);
    gtk_box_pack_start(GTK_BOX(card), grid, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(box), card, FALSE, FALSE, 0);

    card = card_new("Volumes", NULL);
    gtk_widget_set_size_request(card, 230, -1);
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    w->volumes = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_container_add(GTK_CONTAINER(scroll), w->volumes);
    gtk_box_pack_start(GTK_BOX(card), scroll, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(box), card, FALSE, FALSE, 0);
    return box;
}

static GtkWidget *build_network(Win *w) {
    GdkRGBA accent, second;
    style_colors(&accent, &second, NULL, NULL);
    GtkWidget *box = panel_box();
    GtkWidget *card = card_new("Packets", NULL);
    GtkWidget *grid = stat_grid();
    w->net_packets_in = stat_row(grid, 0, "Packets in", "first");
    w->net_packets_out = stat_row(grid, 1, "Packets out", "second");
    w->net_packets_in_rate = stat_row(grid, 2, "Packets in/sec", NULL);
    w->net_packets_out_rate = stat_row(grid, 3, "Packets out/sec", NULL);
    gtk_box_pack_start(GTK_BOX(card), grid, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(box), card, FALSE, FALSE, 0);

    w->net_graph = graph_new(GRAPH_MIRROR, FALSE, 2);
    graph_set_colors(w->net_graph, &accent, &second);
    graph_set_format(w->net_graph, fmt_rate);
    gtk_box_pack_start(GTK_BOX(box), graph_card("Data", w->net_graph, NULL), TRUE, TRUE, 0);

    card = card_new("Data", NULL);
    grid = stat_grid();
    w->net_received = stat_row(grid, 0, "Data received", "first");
    w->net_sent = stat_row(grid, 1, "Data sent", "second");
    w->net_received_rate = stat_row(grid, 2, "Data received/sec", NULL);
    w->net_sent_rate = stat_row(grid, 3, "Data sent/sec", NULL);
    gtk_box_pack_start(GTK_BOX(card), grid, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(box), card, FALSE, FALSE, 0);

    card = card_new("Interfaces", NULL);
    gtk_widget_set_size_request(card, 230, -1);
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    w->ifaces = stat_grid();
    gtk_container_add(GTK_CONTAINER(scroll), w->ifaces);
    gtk_box_pack_start(GTK_BOX(card), scroll, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(box), card, FALSE, FALSE, 0);
    return box;
}

/* ---- Filling the panels ---- */

static void update_volumes(Win *w, System *s) {
    GList *old = gtk_container_get_children(GTK_CONTAINER(w->volumes));
    gboolean rebuild = g_list_length(old) != s->volumes->len;
    g_list_free(old);
    if (rebuild) {
        gtk_container_foreach(GTK_CONTAINER(w->volumes), destroy_child, NULL);
        for (guint i = 0; i < s->volumes->len; i++) {
            GtkWidget *item = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
            GtkWidget *head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
            GtkWidget *name = label_new("", "sm-value", 0), *size = label_new("", "sm-key", 1);
            gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_MIDDLE);
            gtk_box_pack_start(GTK_BOX(head), name, TRUE, TRUE, 0);
            gtk_box_pack_end(GTK_BOX(head), size, FALSE, FALSE, 0);
            GtkWidget *level = gtk_level_bar_new();
            gtk_style_context_add_class(gtk_widget_get_style_context(level), "sm-level");
            gtk_level_bar_remove_offset_value(GTK_LEVEL_BAR(level), GTK_LEVEL_BAR_OFFSET_LOW);
            gtk_level_bar_remove_offset_value(GTK_LEVEL_BAR(level), GTK_LEVEL_BAR_OFFSET_HIGH);
            gtk_level_bar_remove_offset_value(GTK_LEVEL_BAR(level), GTK_LEVEL_BAR_OFFSET_FULL);
            gtk_level_bar_add_offset_value(GTK_LEVEL_BAR(level), "high", 0.9);
            gtk_level_bar_add_offset_value(GTK_LEVEL_BAR(level), "normal", 0.0);
            gtk_box_pack_start(GTK_BOX(item), head, FALSE, FALSE, 0);
            gtk_box_pack_start(GTK_BOX(item), level, FALSE, FALSE, 0);
            g_object_set_data(G_OBJECT(item), "name", name);
            g_object_set_data(G_OBJECT(item), "size", size);
            g_object_set_data(G_OBJECT(item), "level", level);
            gtk_box_pack_start(GTK_BOX(w->volumes), item, FALSE, FALSE, 0);
        }
        gtk_widget_show_all(w->volumes);
    }
    GList *items = gtk_container_get_children(GTK_CONTAINER(w->volumes));
    guint i = 0;
    for (GList *l = items; l && i < s->volumes->len; l = l->next, i++) {
        Volume *v = s->volumes->pdata[i];
        set_label(g_object_get_data(l->data, "name"), g_str_equal(v->mount, "/") ? g_strdup("System (/)") : g_strdup(v->mount));
        g_autofree char *used = format_bytes(v->used);
        g_autofree char *size = format_bytes(v->size);
        set_label(g_object_get_data(l->data, "size"), g_strdup_printf("%s of %s", used, size));
        gtk_level_bar_set_value(g_object_get_data(l->data, "level"), v->size ? (double)v->used / v->size : 0);
    }
    g_list_free(items);
}

static void update_ifaces(Win *w, System *s) {
    gtk_container_foreach(GTK_CONTAINER(w->ifaces), destroy_child, NULL);
    for (guint i = 0; i < s->ifaces->len; i++) {
        Iface *f = s->ifaces->pdata[i];
        GtkWidget *value = stat_row(w->ifaces, (int)i, f->name, NULL);
        g_autofree char *down = format_rate(f->rx_rate), *up = format_rate(f->tx_rate);
        set_label(value, f->up ? g_strdup_printf("↓ %s  ↑ %s", down, up) : g_strdup("Not connected"));
    }
    gtk_widget_show_all(w->ifaces);
}

static void update_panels(Win *w, gboolean push) {
    System *s = sample_system();
    GdkRGBA accent, second, warn, danger;
    style_colors(&accent, &second, &warn, &danger);
    /* All graphs collect history, so a tab shows its past when it is opened. */
    double busy = 100 - s->cpu_idle;
    double mem_fraction = s->mem_total ? (double)s->mem_used / s->mem_total : 0;
    const GdkRGBA *pressure_color = s->pressure_some > 30 ? &danger : s->pressure_some > 10 ? &warn : &accent;
    if (push) {
        graph_push(w->cpu_graph, s->cpu_user, s->cpu_system);
        graph_set_colors(w->mem_graph, pressure_color, NULL);
        graph_push(w->mem_graph, mem_fraction * 100, 0);
        if (w->gpu_graph) {
            graph_push(w->gpu_graph, s->gpu.util, 0);
            graph_push(w->gpu_vram_graph, s->gpu.vram_total ? 100.0 * s->gpu.vram_used / s->gpu.vram_total : 0, 0);
        }
        graph_push(w->disk_graph, s->disk_read_rate, s->disk_write_rate);
        graph_push(w->net_graph, s->net_rx_rate, s->net_tx_rate);
    }

    switch (w->tab) {
    case TAB_CPU: {
        g_autofree char *text = g_strdup_printf("%.0f%%", busy);
        ring_set(w->cpu_ring, busy / 100, text, busy > 90 ? &warn : &accent);
        set_label(w->cpu_user, g_strdup_printf("%.1f%%", s->cpu_user));
        set_label(w->cpu_system, g_strdup_printf("%.1f%%", s->cpu_system));
        set_label(w->cpu_idle, g_strdup_printf("%.1f%%", s->cpu_idle));
        bars_set(w->cpu_bars, s->core_load, s->cores, &accent);
        set_label(w->cpu_model, g_strdup_printf("%s%s%d threads", s->cpu_model ? s->cpu_model : "",
                                                s->cpu_model ? " · " : "", s->cores));
        set_label(w->cpu_processes, format_number(s->processes));
        set_label(w->cpu_threads, format_number(s->threads));
        set_label(w->cpu_load, g_strdup_printf("%.2f  %.2f  %.2f", s->load1, s->load5, s->load15));
        set_label(w->cpu_speed, s->cpu_mhz > 0 ? g_strdup_printf("%.2f GHz", s->cpu_mhz / 1000) : g_strdup("–"));
        set_label(w->cpu_temp, s->cpu_temperature >= 0 ? g_strdup_printf("%.0f °C", s->cpu_temperature) : g_strdup("–"));
        guint64 d = s->uptime / 86400, h = s->uptime / 3600 % 24, m = s->uptime / 60 % 60;
        set_label(w->cpu_uptime, d ? g_strdup_printf("%" G_GUINT64_FORMAT " d %" G_GUINT64_FORMAT " h", d, h)
                                   : g_strdup_printf("%" G_GUINT64_FORMAT " h %" G_GUINT64_FORMAT " min", h, m));
        break;
    }
    case TAB_MEMORY: {
        g_autofree char *text = g_strdup_printf("%.0f%%", mem_fraction * 100);
        ring_set(w->mem_ring, mem_fraction, text, pressure_color);
        GtkStyleContext *st = gtk_widget_get_style_context(w->mem_state);
        gtk_style_context_remove_class(st, "warn");
        gtk_style_context_remove_class(st, "danger");
        if (s->pressure_some > 30) gtk_style_context_add_class(st, "danger");
        else if (s->pressure_some > 10) gtk_style_context_add_class(st, "warn");
        set_label(w->mem_state, g_strdup(s->pressure_some > 30 ? "High pressure" : s->pressure_some > 10 ? "Some pressure"
                                                                                                        : "Normal"));
        set_label(w->mem_physical, format_bytes(s->mem_total));
        set_label(w->mem_used, format_bytes(s->mem_used));
        set_label(w->mem_cached, format_bytes(s->mem_cached));
        if (s->swap_total) {
            g_autofree char *used = format_bytes(s->swap_used), *total = format_bytes(s->swap_total);
            set_label(w->mem_swap, g_strdup_printf("%s of %s", used, total));
        } else set_label(w->mem_swap, g_strdup("No swap"));
        set_label(w->mem_app, format_bytes(s->mem_app));
        set_label(w->mem_kernel, format_bytes(s->mem_kernel));
        set_label(w->mem_shared, format_bytes(s->mem_shared));
        if (s->zram_orig) {
            g_autofree char *orig = format_bytes(s->zram_orig), *compr = format_bytes(s->zram_compr);
            set_label(w->mem_compressed, g_strdup_printf("%s in %s", orig, compr));
        } else set_label(w->mem_compressed, g_strdup("–"));
        break;
    }
    case TAB_GPU:
        if (!w->gpu_graph) break;
        {
            g_autofree char *text = g_strdup_printf("%.0f%%", s->gpu.util);
            ring_set(w->gpu_ring, s->gpu.util / 100, text, &accent);
            g_autofree char *used = format_bytes(s->gpu.vram_used), *total = format_bytes(s->gpu.vram_total);
            set_label(w->gpu_vram, s->gpu.vram_total ? g_strdup_printf("%s of %s video memory", used, total) : g_strdup(""));
            set_label(w->gpu_temp, s->gpu.temperature >= 0 ? g_strdup_printf("%.0f °C", s->gpu.temperature) : g_strdup("–"));
            set_label(w->gpu_power, s->gpu.power < 0 ? g_strdup("–") : s->gpu.power_limit > 0
                ? g_strdup_printf("%.0f W of %.0f W", s->gpu.power, s->gpu.power_limit) : g_strdup_printf("%.0f W", s->gpu.power));
            set_label(w->gpu_clock, s->gpu.clock_mhz >= 0 ? g_strdup_printf("%d MHz", s->gpu.clock_mhz) : g_strdup("–"));
            set_label(w->gpu_mem_clock, s->gpu.mem_clock_mhz >= 0 ? g_strdup_printf("%d MHz", s->gpu.mem_clock_mhz) : g_strdup("–"));
            set_label(w->gpu_fan, s->gpu.fan >= 0 ? g_strdup_printf("%d%%", s->gpu.fan) : g_strdup("–"));
            set_label(w->gpu_codec, s->gpu.encoder >= 0 ? g_strdup_printf("%d%% / %d%%", s->gpu.encoder, s->gpu.decoder)
                                                        : g_strdup("–"));
        }
        break;
    case TAB_DISK:
        set_label(w->disk_reads, format_number(s->disk_read_ops_total));
        set_label(w->disk_writes, format_number(s->disk_write_ops_total));
        set_label(w->disk_reads_rate, g_strdup_printf("%.0f", s->disk_read_ops));
        set_label(w->disk_writes_rate, g_strdup_printf("%.0f", s->disk_write_ops));
        set_label(w->disk_read, format_bytes(s->disk_read_total));
        set_label(w->disk_written, format_bytes(s->disk_write_total));
        set_label(w->disk_read_rate, format_rate(s->disk_read_rate));
        set_label(w->disk_write_rate, format_rate(s->disk_write_rate));
        update_volumes(w, s);
        break;
    case TAB_NETWORK:
        set_label(w->net_packets_in, format_number(s->net_rx_packets));
        set_label(w->net_packets_out, format_number(s->net_tx_packets));
        set_label(w->net_packets_in_rate, g_strdup_printf("%.0f", s->net_rx_packets_rate));
        set_label(w->net_packets_out_rate, g_strdup_printf("%.0f", s->net_tx_packets_rate));
        set_label(w->net_received, format_bytes(s->net_rx_total));
        set_label(w->net_sent, format_bytes(s->net_tx_total));
        set_label(w->net_received_rate, format_rate(s->net_rx_rate));
        set_label(w->net_sent_rate, format_rate(s->net_tx_rate));
        update_ifaces(w, s);
        break;
    default: break;
    }
}

/* ---- The clock ---- */

static void refresh(Win *w, gboolean take_sample) {
    /* Counting sockets walks every process's open files: only for the Network tab. */
    if (take_sample) sample_refresh(w->tab == TAB_NETWORK);
    update_table(w);
    update_panels(w, take_sample);
    selection_changed(NULL, w);
    for (GSList *l = w->infos; l; l = l->next) info_update(l->data);
}

static gboolean tick(gpointer data) {
    refresh(data, TRUE);
    return G_SOURCE_CONTINUE;
}

static void schedule(Win *w) {
    int seconds = monitor_prefs ? g_settings_get_int(monitor_prefs, "interval") : 2;
    if (w->timer) g_source_remove(w->timer);
    w->timer = g_timeout_add_seconds((guint)CLAMP(seconds, 1, 10), tick, w);
}

static void destroyed(GtkWidget *widget, gpointer data) {
    Win *w = data;
    if (monitor_prefs && !gtk_window_is_maximized(GTK_WINDOW(widget))) {
        int width, height;
        gtk_window_get_size(GTK_WINDOW(widget), &width, &height);
        g_settings_set_int(monitor_prefs, "window-width", width);
        g_settings_set_int(monitor_prefs, "window-height", height);
    }
    if (monitor_prefs) g_settings_set_boolean(monitor_prefs, "window-maximized", gtk_window_is_maximized(GTK_WINDOW(widget)));
    if (w->timer) g_source_remove(w->timer);
    g_hash_table_destroy(w->rows);
    g_hash_table_destroy(w->icons);
    g_free(w->view_mode);
    g_free(w);
}

static void interface_changed(GSettings *s, const char *key, GtkWidget *window) {
    (void)s; (void)key;
    Win *w = g_object_get_data(G_OBJECT(window), "monitor-window");
    if (!w) return;
    GdkRGBA accent, second;
    style_colors(&accent, &second, NULL, NULL);
    graph_set_colors(w->cpu_graph, &accent, &second);
    if (w->gpu_graph) { graph_set_colors(w->gpu_graph, &accent, NULL); graph_set_colors(w->gpu_vram_graph, &second, NULL); }
    graph_set_colors(w->disk_graph, &accent, &second);
    graph_set_colors(w->net_graph, &accent, &second);
}

/* ---- The window ---- */

static GtkTreeViewColumn *number_column(Win *w, guint index) {
    GtkCellRenderer *cell = gtk_cell_renderer_text_new();
    g_object_set(cell, "xalign", table[index].format == F_TEXT ? 0.0 : 1.0, "xpad", 10, NULL);
    g_object_set_data(G_OBJECT(cell), "format", GINT_TO_POINTER(table[index].format));
    GtkTreeViewColumn *col = gtk_tree_view_column_new();
    gtk_tree_view_column_set_title(col, table[index].title);
    gtk_tree_view_column_pack_start(col, cell, TRUE);
    gtk_tree_view_column_set_cell_data_func(col, cell, cell_text, GINT_TO_POINTER(table[index].column), NULL);
    gtk_tree_view_column_set_sort_column_id(col, table[index].column);
    gtk_tree_view_column_set_resizable(col, TRUE);
    gtk_tree_view_column_set_min_width(col, table[index].width);
    gtk_tree_view_column_set_alignment(col, table[index].format == F_TEXT ? 0.0 : 1.0);
    gtk_tree_view_append_column(w->view, col);
    return col;
}

static GtkWidget *build_table(Win *w) {
    w->store = gtk_list_store_new(N_COLUMNS, G_TYPE_INT, G_TYPE_ICON, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_DOUBLE,
                                  G_TYPE_DOUBLE, G_TYPE_INT, G_TYPE_UINT64, G_TYPE_UINT64, G_TYPE_UINT64, G_TYPE_DOUBLE,
                                  G_TYPE_DOUBLE, G_TYPE_UINT64, G_TYPE_UINT64, G_TYPE_DOUBLE, G_TYPE_UINT64, G_TYPE_INT,
                                  G_TYPE_STRING, G_TYPE_STRING, G_TYPE_UINT, G_TYPE_BOOLEAN, G_TYPE_BOOLEAN,
                                  G_TYPE_BOOLEAN, G_TYPE_STRING, G_TYPE_INT, G_TYPE_STRING);
    w->filter = gtk_tree_model_filter_new(GTK_TREE_MODEL(w->store), NULL);
    gtk_tree_model_filter_set_visible_func(GTK_TREE_MODEL_FILTER(w->filter), row_visible, w, NULL);
    w->sort = gtk_tree_model_sort_new_with_model(w->filter);
    w->view = GTK_TREE_VIEW(gtk_tree_view_new_with_model(w->sort));
    g_object_unref(w->sort);
    gtk_tree_view_set_enable_search(w->view, FALSE);
    gtk_tree_view_set_fixed_height_mode(w->view, FALSE);
    gtk_tree_view_set_grid_lines(w->view, GTK_TREE_VIEW_GRID_LINES_NONE);
    g_object_set(w->view, "activate-on-single-click", FALSE, NULL);

    /* The name, with the app's icon. */
    GtkTreeViewColumn *col = gtk_tree_view_column_new();
    gtk_tree_view_column_set_title(col, "Process Name");
    GtkCellRenderer *icon = gtk_cell_renderer_pixbuf_new();
    g_object_set(icon, "stock-size", GTK_ICON_SIZE_MENU, "xpad", 6, "width", 28, NULL);
    gtk_tree_view_column_pack_start(col, icon, FALSE);
    gtk_tree_view_column_add_attribute(col, icon, "gicon", C_ICON);
    GtkCellRenderer *name = gtk_cell_renderer_text_new();
    g_object_set(name, "ellipsize", PANGO_ELLIPSIZE_END, "ypad", 4, NULL);
    gtk_tree_view_column_pack_start(col, name, TRUE);
    gtk_tree_view_column_add_attribute(col, name, "text", C_NAME);
    gtk_tree_view_column_set_sort_column_id(col, C_NAME);
    gtk_tree_view_column_set_expand(col, TRUE);
    gtk_tree_view_column_set_resizable(col, TRUE);
    gtk_tree_view_column_set_min_width(col, 240);
    gtk_tree_view_append_column(w->view, col);
    w->name_column = col;
    for (guint i = 0; i < G_N_ELEMENTS(table); i++) w->columns[i] = number_column(w, i);
    g_signal_connect(w->sort, "sort-column-changed", G_CALLBACK(sort_changed), w);

    GtkTreeSelection *selection = gtk_tree_view_get_selection(w->view);
    g_signal_connect(selection, "changed", G_CALLBACK(selection_changed), w);
    g_signal_connect(w->view, "button-press-event", G_CALLBACK(view_pressed), w);
    g_signal_connect(w->view, "row-activated", G_CALLBACK(row_activated), w);
    gtk_widget_set_has_tooltip(GTK_WIDGET(w->view), FALSE);
    gtk_tree_view_set_tooltip_column(w->view, C_COMMAND);

    w->scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_style_context_add_class(gtk_widget_get_style_context(w->scroll), "sm-table");
    gtk_container_add(GTK_CONTAINER(w->scroll), GTK_WIDGET(w->view));
    gtk_widget_set_vexpand(w->scroll, TRUE);
    return w->scroll;
}

static GtkWidget *build_header(Win *w) {
    GtkWidget *header = gtk_header_bar_new();
    gtk_header_bar_set_show_close_button(GTK_HEADER_BAR(header), TRUE);
    gtk_style_context_add_class(gtk_widget_get_style_context(header), "sm-bar");

    GtkWidget *titles = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_valign(titles, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(titles), label_new("System Monitor", "sm-title", 0), FALSE, FALSE, 0);
    w->subtitle = label_new("All Processes", "sm-subtitle", 0);
    gtk_box_pack_start(GTK_BOX(titles), w->subtitle, FALSE, FALSE, 0);
    gtk_widget_set_margin_end(titles, 10);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), titles);

    GtkWidget *tools = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 2);
    w->stop = gtk_button_new_from_icon_name("process-stop-symbolic", GTK_ICON_SIZE_BUTTON);
    gtk_widget_set_tooltip_text(w->stop, "Quit the selected process (Delete)");
    w->info = gtk_button_new_from_icon_name("dialog-information-symbolic", GTK_ICON_SIZE_BUTTON);
    gtk_widget_set_tooltip_text(w->info, "Information about the selected process (Ctrl+I)");
    GtkWidget *more = gtk_menu_button_new();
    gtk_button_set_image(GTK_BUTTON(more), gtk_image_new_from_icon_name("view-more-symbolic", GTK_ICON_SIZE_BUTTON));
    gtk_widget_set_tooltip_text(more, "Which processes to show, and how often to update");
    GMenu *menu = g_menu_new(), *section = g_menu_new(), *interval = g_menu_new();
    for (guint i = 0; i < G_N_ELEMENTS(views); i++) {
        g_autofree char *action = g_strdup_printf("win.view::%s", views[i].id);
        g_menu_append(section, views[i].title, action);
    }
    g_menu_append_section(menu, NULL, G_MENU_MODEL(section));
    g_menu_append(interval, "Update Every Second", "win.interval::1");
    g_menu_append(interval, "Update Every 2 Seconds", "win.interval::2");
    g_menu_append(interval, "Update Every 5 Seconds", "win.interval::5");
    g_menu_append_section(menu, NULL, G_MENU_MODEL(interval));
    gtk_menu_button_set_menu_model(GTK_MENU_BUTTON(more), G_MENU_MODEL(menu));
    g_object_unref(menu); g_object_unref(section); g_object_unref(interval);
    GtkWidget *buttons[] = {w->stop, w->info, more};
    for (guint i = 0; i < G_N_ELEMENTS(buttons); i++) {
        gtk_style_context_add_class(gtk_widget_get_style_context(buttons[i]), "sm-tool");
        gtk_widget_set_valign(buttons[i], GTK_ALIGN_CENTER);
        gtk_box_pack_start(GTK_BOX(tools), buttons[i], FALSE, FALSE, 0);
    }
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), tools);
    g_signal_connect(w->stop, "clicked", G_CALLBACK(stop_clicked), w);
    g_signal_connect(w->info, "clicked", G_CALLBACK(info_clicked), w);

    GtkWidget *tabs = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 2);
    gtk_style_context_add_class(gtk_widget_get_style_context(tabs), "sm-tabs");
    gtk_widget_set_valign(tabs, GTK_ALIGN_CENTER);
    GSList *group = NULL;
    for (int t = 0; t < TABS; t++) {
        w->tabs[t] = gtk_radio_button_new_with_label(group, tab_titles[t]);
        group = gtk_radio_button_get_group(GTK_RADIO_BUTTON(w->tabs[t]));
        gtk_toggle_button_set_mode(GTK_TOGGLE_BUTTON(w->tabs[t]), FALSE);
        g_object_set_data(G_OBJECT(w->tabs[t]), "tab", GINT_TO_POINTER(t));
        g_autofree char *tip = g_strdup_printf("Ctrl+%d", t + 1);
        gtk_widget_set_tooltip_text(w->tabs[t], tip);
        gtk_box_pack_start(GTK_BOX(tabs), w->tabs[t], FALSE, FALSE, 0);
    }
    gtk_header_bar_set_custom_title(GTK_HEADER_BAR(header), tabs);

    w->search = gtk_search_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(w->search), "Search");
    gtk_style_context_add_class(gtk_widget_get_style_context(w->search), "sm-search");
    gtk_widget_set_valign(w->search, GTK_ALIGN_CENTER);
    g_signal_connect(w->search, "search-changed", G_CALLBACK(search_changed), w);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(header), w->search);
    return header;
}

GtkWidget *monitor_window_new(GtkApplication *app) {
    Win *w = g_new0(Win, 1);
    w->rows = g_hash_table_new_full(NULL, NULL, NULL, row_free);
    w->icons = build_icons();
    for (int t = 0; t < TABS; t++) { w->sort_column[t] = default_sort[t]; w->sort_order[t] = GTK_SORT_DESCENDING; }
    w->window = gtk_application_window_new(app);
    g_object_set_data(G_OBJECT(w->window), "win", w);
    gtk_window_set_title(GTK_WINDOW(w->window), "System Monitor");
    gtk_window_set_icon_name(GTK_WINDOW(w->window), "org.stillo.Monitor");
    gtk_style_context_add_class(gtk_widget_get_style_context(w->window), "stillo-monitor");
    int width = monitor_prefs ? g_settings_get_int(monitor_prefs, "window-width") : 1080;
    int height = monitor_prefs ? g_settings_get_int(monitor_prefs, "window-height") : 720;
    gtk_window_set_default_size(GTK_WINDOW(w->window), width, height);
    if (monitor_prefs && g_settings_get_boolean(monitor_prefs, "window-maximized"))
        gtk_window_maximize(GTK_WINDOW(w->window));
    gtk_window_set_titlebar(GTK_WINDOW(w->window), build_header(w));

    g_autofree char *view = monitor_prefs ? g_settings_get_string(monitor_prefs, "view") : g_strdup("all");
    int interval = monitor_prefs ? g_settings_get_int(monitor_prefs, "interval") : 2;
    g_autofree char *interval_text = g_strdup_printf("%d", interval);
    GSimpleAction *view_act = g_simple_action_new_stateful("view", G_VARIANT_TYPE_STRING, g_variant_new_string(view));
    g_signal_connect(view_act, "change-state", G_CALLBACK(view_action), w);
    GSimpleAction *interval_act = g_simple_action_new_stateful("interval", G_VARIANT_TYPE_STRING,
                                                               g_variant_new_string(interval_text));
    g_signal_connect(interval_act, "change-state", G_CALLBACK(interval_action), w);
    g_action_map_add_action(G_ACTION_MAP(w->window), G_ACTION(view_act));
    g_action_map_add_action(G_ACTION_MAP(w->window), G_ACTION(interval_act));
    g_object_unref(view_act); g_object_unref(interval_act);

    GtkWidget *body = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_box_pack_start(GTK_BOX(body), build_table(w), TRUE, TRUE, 0);
    w->empty = label_new("No processes match", "sm-empty", 0.5);
    gtk_widget_set_vexpand(w->empty, TRUE);
    gtk_widget_set_no_show_all(w->empty, TRUE);
    gtk_box_pack_start(GTK_BOX(body), w->empty, TRUE, TRUE, 0);
    w->stack = gtk_stack_new();
    gtk_stack_set_transition_type(GTK_STACK(w->stack), GTK_STACK_TRANSITION_TYPE_CROSSFADE);
    gtk_stack_set_transition_duration(GTK_STACK(w->stack), 180);
    gtk_stack_set_homogeneous(GTK_STACK(w->stack), FALSE);
    gtk_stack_add_named(GTK_STACK(w->stack), build_cpu(w), "cpu");
    gtk_stack_add_named(GTK_STACK(w->stack), build_memory(w), "memory");
    gtk_stack_add_named(GTK_STACK(w->stack), build_gpu(w), "gpu");
    gtk_stack_add_named(GTK_STACK(w->stack), build_disk(w), "disk");
    gtk_stack_add_named(GTK_STACK(w->stack), build_network(w), "network");
    gtk_box_pack_end(GTK_BOX(body), w->stack, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(w->window), body);

    g_signal_connect(w->window, "key-press-event", G_CALLBACK(key_pressed), w);
    g_signal_connect(w->window, "destroy", G_CALLBACK(destroyed), w);
    g_object_set_data(G_OBJECT(w->window), "monitor-window", w);
    if (interface_prefs) { /* the handlers go away with the window */
        g_signal_connect_object(interface_prefs, "changed::color-scheme", G_CALLBACK(interface_changed), w->window, 0);
        g_signal_connect_object(interface_prefs, "changed::gtk-theme", G_CALLBACK(interface_changed), w->window, 0);
    }
    gtk_widget_show_all(w->window);

    w->view_mode = g_strdup("all");
    set_view(w, view);
    g_autofree char *tab = monitor_prefs ? g_settings_get_string(monitor_prefs, "tab") : g_strdup("cpu");
    w->tab = TAB_CPU;
    for (int t = 0; t < TABS; t++)
        if (g_str_equal(tab, tab_names[t])) w->tab = (Tab)t;
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(w->tabs[w->tab]), TRUE);
    for (int t = 0; t < TABS; t++) g_signal_connect(w->tabs[t], "toggled", G_CALLBACK(tab_toggled), w);
    apply_tab(w); /* also takes the first sample */
    schedule(w);
    gtk_widget_grab_focus(GTK_WIDGET(w->view));
    return w->window;
}
