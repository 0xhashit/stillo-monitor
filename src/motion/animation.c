#include "animation.h"
#include <math.h>

#if defined(GTK_STILLO_API) && defined(FG_ANIMATE_DYNAMIC)
#include <dlfcn.h>
#endif

double fg_ease(FgEasing easing, double t) {
#if defined(GTK_STILLO_API) && !defined(FG_ANIMATE_DYNAMIC)
    return gtk_stillo_ease(easing, t);
#else
    t = CLAMP(t, 0, 1);
    switch (easing) {
    case FG_LINEAR: return t;
    case FG_IN_CUBIC: return t * t * t;
    case FG_OUT_CUBIC: return 1 - (1 - t) * (1 - t) * (1 - t);
    case FG_SMOOTHSTEP: return t * t * (3 - 2 * t);
    }
    g_return_val_if_reached(t);
#endif
}

#if !defined(GTK_STILLO_API) || defined(FG_ANIMATE_DYNAMIC)
/* Ordinary GTK 3 builds follow the same clock, cancellation and reduced-motion contract. */
typedef struct {
    gint64 start, duration;
    FgEasing easing;
    gboolean repeat;
    FgFrame frame;
    gpointer data;
} Animation;

static gboolean motion_enabled(GtkWidget *widget) {
    gboolean enabled;
    g_object_get(gtk_widget_get_settings(widget), "gtk-enable-animations", &enabled, NULL);
    return enabled;
}

static gboolean advance(GtkWidget *widget, GdkFrameClock *clock, gpointer data) {
    Animation *a = data;
    gint64 now = gdk_frame_clock_get_frame_time(clock);
    if (!a->start) a->start = now;
    gint64 elapsed = MAX(0, now - a->start);
    if (a->repeat) elapsed %= a->duration;
    double progress = 1;
    if (elapsed < a->duration && motion_enabled(widget)) {
        double value = fg_ease(a->easing, (double)elapsed / a->duration);
        progress = MIN(value, nextafter(1., 0.));
    }
    return a->frame(widget, progress, a->data) && progress < 1;
}

static guint start(GtkWidget *widget, guint ms, FgEasing easing, gboolean repeat, FgFrame frame, gpointer data) {
#ifdef GTK_STILLO_API
    /* System Monitor also ships independently and must run on stock GTK even when built on Stillo. */
    static __typeof__(&gtk_stillo_widget_animate) animate;
    static gboolean checked;
    if (!checked) {
        animate = dlsym(RTLD_DEFAULT, "gtk_stillo_widget_animate");
        checked = TRUE;
    }
    if (animate) return animate(widget, ms, easing, repeat, frame, data, NULL);
#endif
    if (!ms || !motion_enabled(widget)) {
        frame(widget, 1, data);
        return 0;
    }
    Animation *a = g_new(Animation, 1);
    *a = (Animation){0, (gint64)ms * 1000, easing, repeat, frame, data};
    return gtk_widget_add_tick_callback(widget, advance, a, g_free);
}
#endif

void fg_animate(GtkWidget *widget, guint *tick, guint ms, FgEasing easing, gboolean repeat,
                FgFrame frame, gpointer data) {
    if (*tick) gtk_widget_remove_tick_callback(widget, *tick);
    *tick = 0;
#if defined(GTK_STILLO_API) && !defined(FG_ANIMATE_DYNAMIC)
    guint id = gtk_stillo_widget_animate(widget, ms, easing, repeat, frame, data, NULL);
#else
    guint id = start(widget, ms, easing, repeat, frame, data);
#endif
    /* A synchronous close can destroy the widget and the struct containing tick. */
    if (id) *tick = id;
}
