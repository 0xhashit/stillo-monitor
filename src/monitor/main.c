/* Stillo System Monitor: the app, its settings and its look.
 *
 *   stillo-monitor [--tab cpu|memory|gpu|disk|network]
 *
 * One window per session; starting it again brings that window forward (on the asked tab). */
#include "monitor.h"
#include "../core/palette.h"
#include <locale.h>

GSettings *monitor_prefs, *interface_prefs;
static GtkCssProvider *provider;

static GSettings *optional_settings(const char *id) {
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema = source ? g_settings_schema_source_lookup(source, id, TRUE) : NULL;
    return schema ? g_settings_new(id) : NULL;
}

gboolean desktop_is_dark(void) {
    if (!interface_prefs) return TRUE;
    g_autofree char *scheme = g_settings_get_string(interface_prefs, "color-scheme");
    return !g_str_equal(scheme, "prefer-light");
}

void style_colors(GdkRGBA *accent, GdkRGBA *second, GdkRGBA *warn, GdkRGBA *danger) {
    gboolean dark = desktop_is_dark();
    if (accent) gdk_rgba_parse(accent, fg_palette_color(fg_palette_current(interface_prefs), dark, FG_TONE_ACCENT));
    if (second) gdk_rgba_parse(second, dark ? "#bf5af2" : "#8944ab");
    if (warn) gdk_rgba_parse(warn, dark ? "#ff9f0a" : "#c96a00");
    if (danger) gdk_rgba_parse(danger, dark ? "#ff453a" : "#d70015");
}

/* Stillo's colours are written out, so the monitor looks the same under another GTK theme. */
static const char css[] =
"@define-color sm_on_accent %s;\n"
"@define-color sm_bg %s;\n@define-color sm_surface %s;\n@define-color sm_view %s;\n@define-color sm_ink %s;\n"
"@define-color sm_muted %s;\n@define-color sm_accent %s;\n@define-color sm_raised %s;\n@define-color sm_second %s;\n"
"window.stillo-monitor, window.stillo-monitor.background { background-color: @sm_bg; color: @sm_ink; }\n"
/* title bar */
"window.stillo-monitor headerbar.sm-bar { min-height: 46px; padding: 0 8px 0 12px; background: @sm_surface;\n"
"  border-bottom: 1px solid alpha(@sm_ink, 0.10); box-shadow: none; }\n"
"window.stillo-monitor headerbar.sm-bar .sm-title { font-weight: 700; font-size: 1.04em; }\n"
"window.stillo-monitor headerbar.sm-bar .sm-subtitle { color: @sm_muted; font-size: 0.86em; }\n"
"window.stillo-monitor headerbar.sm-bar button.sm-tool, window.stillo-monitor headerbar.sm-bar menubutton.sm-tool > button {\n"
"  min-width: 30px; min-height: 30px; padding: 0; border: none; border-radius: 8px;\n"
"  background: none; box-shadow: none; color: alpha(@sm_ink, 0.80); }\n"
"window.stillo-monitor headerbar.sm-bar button.sm-tool:hover, window.stillo-monitor headerbar.sm-bar menubutton.sm-tool > button:hover {\n"
"  background-color: alpha(@sm_ink, 0.08); color: @sm_ink; }\n"
"window.stillo-monitor headerbar.sm-bar button.sm-tool:disabled { color: alpha(@sm_ink, 0.28); }\n"
"window.stillo-monitor headerbar.sm-bar menubutton.sm-tool > button:checked { background-color: alpha(@sm_ink, 0.12); }\n"
/* the segmented tabs */
"window.stillo-monitor .sm-tabs { padding: 2px; border-radius: 9px; background-color: alpha(@sm_ink, 0.07);\n"
"  box-shadow: inset 0 0 0 1px alpha(@sm_ink, 0.04); }\n"
"window.stillo-monitor .sm-tabs button { min-height: 26px; padding: 0 14px; border: none; border-radius: 7px;\n"
"  background: none; box-shadow: none; color: alpha(@sm_ink, 0.78); font-weight: 500;\n"
"  transition: background-color 160ms ease-out, color 160ms ease-out, box-shadow 160ms ease-out; }\n"
"window.stillo-monitor .sm-tabs button:hover { color: @sm_ink; background-color: alpha(@sm_ink, 0.05); }\n"
"window.stillo-monitor .sm-tabs button:checked { background-color: @sm_raised; color: @sm_ink; font-weight: 600;\n"
"  box-shadow: 0 1px 2px alpha(black, 0.20), 0 0 0 1px alpha(@sm_ink, 0.06), inset 0 1px alpha(white, 0.06); }\n"
"window.stillo-monitor entry.sm-search { min-height: 30px; border-radius: 9px; min-width: 210px;\n"
"  background-color: alpha(@sm_ink, 0.07); border: 1px solid transparent; box-shadow: none; }\n"
"window.stillo-monitor entry.sm-search:focus { border-color: alpha(@sm_accent, 0.75);\n"
"  box-shadow: 0 0 0 3px alpha(@sm_accent, 0.25); background-color: @sm_view; }\n"
/* the process table */
"window.stillo-monitor .sm-table, window.stillo-monitor .sm-table treeview.view { background-color: @sm_view; }\n"
"window.stillo-monitor treeview.view { color: @sm_ink; font-feature-settings: \"tnum\"; }\n"
"window.stillo-monitor treeview.view:selected { background-color: @sm_accent; color: @sm_on_accent; }\n"
"window.stillo-monitor treeview.view:selected:backdrop { background-color: alpha(@sm_ink, 0.16); color: @sm_ink; }\n"
"window.stillo-monitor treeview.view.even { background-color: alpha(@sm_ink, 0.028); }\n"
"window.stillo-monitor treeview.view header button { padding: 5px 10px; border: none; border-radius: 0;\n"
"  background: @sm_view; box-shadow: inset 0 -1px alpha(@sm_ink, 0.10), inset -1px 0 alpha(@sm_ink, 0.06);\n"
"  color: @sm_muted; font-size: 0.86em; font-weight: 600; }\n"
"window.stillo-monitor treeview.view header button:hover { color: @sm_ink; background: alpha(@sm_ink, 0.04); }\n"
"window.stillo-monitor treeview.view header button.sorted { color: @sm_ink; }\n"
"window.stillo-monitor .sm-empty { color: @sm_muted; font-size: 1.05em; }\n"
/* the bottom panel */
"window.stillo-monitor .sm-panel { padding: 12px 14px 14px; background-color: @sm_surface;\n"
"  border-top: 1px solid alpha(@sm_ink, 0.10); }\n"
"window.stillo-monitor .sm-card { padding: 12px 14px; border-radius: 14px; background-color: @sm_raised;\n"
"  box-shadow: 0 1px 2px alpha(black, 0.10), 0 0 0 1px alpha(@sm_ink, 0.06); }\n"
"window.stillo-monitor .sm-card-title { font-weight: 700; font-size: 0.9em; }\n"
"window.stillo-monitor .sm-card-detail { color: @sm_muted; font-size: 0.82em; }\n"
"window.stillo-monitor .sm-key { color: @sm_muted; font-size: 0.9em; }\n"
"window.stillo-monitor .sm-value { font-weight: 600; font-size: 0.9em; font-feature-settings: \"tnum\"; }\n"
"window.stillo-monitor .sm-big { font-weight: 700; font-size: 1.35em; font-feature-settings: \"tnum\"; }\n"
"window.stillo-monitor .sm-state { font-weight: 600; font-size: 0.86em; padding: 1px 8px; border-radius: 9px;\n"
"  background-color: alpha(@sm_accent, 0.15); color: @sm_accent; }\n"
"window.stillo-monitor .sm-state.warn { background-color: alpha(%s, 0.17); color: %s; }\n"
"window.stillo-monitor .sm-state.danger { background-color: alpha(%s, 0.17); color: %s; }\n"
"window.stillo-monitor .sm-dot { min-width: 8px; min-height: 8px; border-radius: 50%%; }\n"
"window.stillo-monitor .sm-dot.first { background-color: @sm_accent; }\n"
"window.stillo-monitor .sm-dot.second { background-color: @sm_second; }\n"
"window.stillo-monitor levelbar.sm-level trough { min-height: 6px; border-radius: 3px; border: none;\n"
"  background-color: alpha(@sm_ink, 0.09); padding: 0; }\n"
"window.stillo-monitor levelbar.sm-level block { min-height: 6px; border-radius: 3px; border: none; }\n"
"window.stillo-monitor levelbar.sm-level block.filled { background-color: @sm_accent; }\n"
"window.stillo-monitor levelbar.sm-level block.filled.high { background-color: %s; }\n"
"window.stillo-monitor levelbar.sm-level block.empty { background: none; }\n"
"window.stillo-monitor .graph { color: @sm_ink; }\n"
/* the info window */
"window.stillo-monitor.sm-info .sm-info-body { padding: 18px 22px 20px; }\n"
"window.stillo-monitor.sm-info .sm-info-name { font-weight: 700; font-size: 1.3em; }\n"
"window.stillo-monitor.sm-info .sm-command { font-family: monospace; font-size: 0.88em; padding: 8px 10px;\n"
"  border-radius: 8px; background-color: alpha(@sm_ink, 0.06); }\n"
"window.stillo-monitor.sm-info button.destructive-action { color: white; }\n";

static void load_style(void) {
    gboolean dark = desktop_is_dark();
    const FgPalette *p = fg_palette_current(interface_prefs);
    const char *warn = dark ? "#ff9f0a" : "#c96a00", *danger = dark ? "#ff453a" : "#d70015";
    g_autofree char *text = g_strdup_printf(css, fg_palette_color(p, dark, FG_TONE_ON_ACCENT),
        fg_palette_or(p, dark, FG_TONE_BACKGROUND, dark ? "#1e1e20" : "#f5f5f7"), fg_palette_or(p, dark, FG_TONE_SURFACE, dark ? "#2a2a2c" : "#ececee"), fg_palette_or(p, dark, FG_TONE_VIEW, dark ? "#232325" : "#ffffff"),
        fg_palette_or(p, dark, FG_TONE_INK, dark ? "#f2f2f7" : "#1d1d1f"), fg_palette_or(p, dark, FG_TONE_MUTED, dark ? "#a1a1a6" : "#6e6e73"), fg_palette_or(p, dark, FG_TONE_ACCENT, dark ? "#0a84ff" : "#007aff"),
        p != &fg_palettes[0] && dark ? "mix(@sm_surface, @sm_ink, 0.07)" : dark ? "#3a3a3d" : "#ffffff", dark ? "#bf5af2" : "#8944ab",
        warn, warn, danger, danger, warn);
    g_autoptr(GError) error = NULL;
    if (!gtk_css_provider_load_from_data(provider, text, -1, &error)) g_warning("System Monitor style: %s", error->message);
    /* Dark widgets for a dark desktop, whatever the GTK theme. */
    g_object_set(gtk_settings_get_default(), "gtk-application-prefer-dark-theme", dark, NULL);
}

static void interface_changed(GSettings *s, const char *key, gpointer unused) {
    (void)s; (void)unused;
    if (g_str_equal(key, "color-scheme") || g_str_equal(key, "gtk-theme")) load_style();
    if (g_str_equal(key, "enable-animations")) graphics_set_animate(g_settings_get_boolean(interface_prefs, key));
}

static Tab tab_from_name(const char *name) {
    static const char *const names[TABS] = {"cpu", "memory", "gpu", "disk", "network"};
    for (int t = 0; name && t < TABS; t++)
        if (g_ascii_strcasecmp(name, names[t]) == 0) return (Tab)t;
    return TABS;
}

static int command_line(GApplication *app, GApplicationCommandLine *cmd, gpointer unused) {
    (void)unused;
    GVariantDict *options = g_application_command_line_get_options_dict(cmd);
    const char *tab = NULL;
    g_variant_dict_lookup(options, "tab", "&s", &tab);
    GtkWindow *window = gtk_application_get_active_window(GTK_APPLICATION(app));
    if (!window) window = GTK_WINDOW(monitor_window_new(GTK_APPLICATION(app)));
    Tab t = tab_from_name(tab);
    if (t < TABS) monitor_window_select_tab(GTK_WIDGET(window), t);
    gtk_window_present(window);
    return 0;
}

static void startup(GApplication *app, gpointer unused) {
    (void)app; (void)unused;
    monitor_prefs = optional_settings("org.stillo.monitor");
    interface_prefs = optional_settings("org.gnome.desktop.interface");
    provider = gtk_css_provider_new();
    load_style();
    gtk_style_context_add_provider_for_screen(gdk_screen_get_default(), GTK_STYLE_PROVIDER(provider),
                                              GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    if (interface_prefs) {
        graphics_set_animate(g_settings_get_boolean(interface_prefs, "enable-animations"));
        g_signal_connect(interface_prefs, "changed", G_CALLBACK(interface_changed), NULL);
    }
    sample_init();
}

int main(int argc, char **argv) {
    setlocale(LC_ALL, "");
    g_set_prgname("stillo-monitor");
    g_set_application_name("System Monitor");
    GtkApplication *app = gtk_application_new("org.stillo.Monitor", G_APPLICATION_HANDLES_COMMAND_LINE);
    static const GOptionEntry entries[] = {
        {"tab", 't', 0, G_OPTION_ARG_STRING, NULL, "Open on a tab: cpu, memory, gpu, disk or network", "TAB"},
        {NULL}};
    g_application_add_main_option_entries(G_APPLICATION(app), entries);
    g_signal_connect(app, "startup", G_CALLBACK(startup), NULL);
    g_signal_connect(app, "command-line", G_CALLBACK(command_line), NULL);
    int status = g_application_run(G_APPLICATION(app), argc, argv);
    g_object_unref(app);
    return status;
}
