/* Stillo's color themes: one table for the shell, the window managers, Settings and the apps.
 *
 * The choice lives in org.stillo.desktop color-theme. The shell turns it into a GTK theme name
 * ("Stillo-Slate-Dark") and publishes that in org.gnome.desktop.interface gtk-theme, which is what everything else
 * reads and watches. Under another desktop or GTK theme that name is not Stillo's, and the first palette applies.
 *
 * The GTK themes are generated from the same colors in data/themes/meson.build; tests/palettes.py compares the two.
 * This header needs only GLib and GIO, so the apps that also build on their own can carry it (repos/export). */
#ifndef STILLO_PALETTE_H
#define STILLO_PALETTE_H

#include <gio/gio.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
    FG_TONE_BACKGROUND, FG_TONE_SURFACE, FG_TONE_VIEW, FG_TONE_INK, FG_TONE_MUTED, FG_TONE_BORDER,
    FG_TONE_ACCENT, FG_TONE_ON_ACCENT, FG_TONES
} FgTone;

typedef struct {
    const char *id, *name;
    const char *accent; /* the closest org.gnome.desktop.interface accent-color, for GTK 4 apps */
    const char *light[FG_TONES], *dark[FG_TONES];
} FgPalette;

static const FgPalette fg_palettes[] = {
    /* The first one is the default: blue on neutral grey. */
    {"stillo", "Stillo", "blue",
     {"#f5f5f7", "#ececee", "#ffffff", "#1d1d1f", "#6e6e73", "#c7c7cc", "#007aff", "#ffffff"},
     {"#1e1e20", "#2c2c2e", "#252527", "#f2f2f7", "#a1a1a6", "#48484a", "#0a84ff", "#ffffff"}},
    {"graphite", "Graphite", "slate",
     {"#f5f5f6", "#ebebec", "#ffffff", "#1d1d1f", "#6c6c70", "#c6c6ca", "#5f5f66", "#ffffff"},
     {"#1c1c1d", "#2a2a2b", "#232324", "#f2f2f4", "#a2a2a6", "#474749", "#7b7b84", "#ffffff"}},
    {"slate", "Slate", "blue",
     {"#f3f5f8", "#e8ecf1", "#ffffff", "#1a2230", "#5f6a7b", "#c3cbd6", "#3f6c9e", "#ffffff"},
     {"#1a1e25", "#272d37", "#20252d", "#eef2f7", "#9aa5b5", "#434c5a", "#4f83bd", "#ffffff"}},
    {"indigo", "Indigo", "purple",
     {"#f6f5f9", "#ecebf2", "#ffffff", "#1e1c28", "#6b6878", "#c9c6d4", "#5856d6", "#ffffff"},
     {"#1d1c23", "#2b2a34", "#24232b", "#f3f2f9", "#a5a2b3", "#484655", "#706ee8", "#ffffff"}},
    {"rose", "Rose", "pink",
     {"#f9f6f7", "#f0ebed", "#ffffff", "#271d21", "#74666b", "#d2c7cb", "#b0476a", "#ffffff"},
     {"#221d1f", "#30292c", "#292326", "#f8f2f4", "#b3a4a9", "#4f4448", "#c75c7f", "#ffffff"}},
    {"sand", "Sand", "orange",
     {"#f8f5f0", "#efeae2", "#fffdfa", "#2a241c", "#736959", "#d3cabd", "#96601f", "#ffffff"},
     {"#201d19", "#2e2a25", "#27231f", "#f6f1e9", "#b0a698", "#4e473e", "#d79a4e", "#241503"}},
    {"ubuntu", "Ubuntu", "orange",
     {"#faf8f8", "#f0ebed", "#ffffff", "#291e26", "#71636b", "#d2c8ce", "#bf3c0d", "#ffffff"},
     {"#262127", "#352d36", "#302a31", "#faf6f8", "#bcaeb9", "#534853", "#ff8858", "#301308"}},
};

/* The palette with this id; the default for an unknown one. */
static inline const FgPalette *fg_palette_find(const char *id) {
    for (gsize i = 0; id && i < G_N_ELEMENTS(fg_palettes); i++)
        if (strcmp(fg_palettes[i].id, id) == 0) return &fg_palettes[i];
    return &fg_palettes[0];
}

/* The GTK theme of a palette: "Stillo-Dark" for the default, "Stillo-Slate-Dark" for the others. */
static inline char *fg_palette_theme(const FgPalette *p, gboolean light) {
    const char *tone = light ? "Light" : "Dark";
    return p == &fg_palettes[0] ? g_strdup_printf("Stillo-%s", tone) : g_strdup_printf("Stillo-%s-%s", p->name, tone);
}

static inline const FgPalette *fg_palette_of_theme(const char *theme) {
    if (theme && g_str_has_prefix(theme, "Stillo-")) {
        const char *rest = theme + strlen("Stillo-");
        for (gsize i = 1; i < G_N_ELEMENTS(fg_palettes); i++) {
            gsize n = strlen(fg_palettes[i].name);
            if (strncmp(rest, fg_palettes[i].name, n) == 0 && rest[n] == '-') return &fg_palettes[i];
        }
    }
    return &fg_palettes[0];
}

/* The palette in use, from org.gnome.desktop.interface (NULL is fine). Watch its gtk-theme key for changes. */
static inline const FgPalette *fg_palette_current(GSettings *interface) {
    if (!interface) return &fg_palettes[0];
    g_autoptr(GSettingsSchema) schema = NULL;
    g_object_get(interface, "settings-schema", &schema, NULL);
    if (!schema || !g_settings_schema_has_key(schema, "gtk-theme")) return &fg_palettes[0];
    g_autofree char *theme = g_settings_get_string(interface, "gtk-theme");
    return fg_palette_of_theme(theme);
}

static inline const char *fg_palette_color(const FgPalette *p, gboolean dark, FgTone tone) {
    return dark ? p->dark[tone] : p->light[tone];
}

/* For an app that fine-tunes a tone of the default palette: its own color there, the palette's in the others. */
static inline const char *fg_palette_or(const FgPalette *p, gboolean dark, FgTone tone, const char *own) {
    return p == &fg_palettes[0] ? own : fg_palette_color(p, dark, tone);
}

/* 0xrrggbb, for the code that paints with cairo or X11. */
static inline unsigned fg_palette_rgb(const FgPalette *p, gboolean dark, FgTone tone) {
    return (unsigned)strtoul(fg_palette_color(p, dark, tone) + 1, NULL, 16);
}

static inline void fg_rgb_parts(unsigned rgb, double out[3]) {
    out[0] = ((rgb >> 16) & 255) / 255.0;
    out[1] = ((rgb >> 8) & 255) / 255.0;
    out[2] = (rgb & 255) / 255.0;
}

#endif
