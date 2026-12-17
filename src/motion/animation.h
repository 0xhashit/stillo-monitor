#pragma once

#include <gtk/gtk.h>

#ifdef GTK_STILLO_API
#include <gtk/gtkstillo.h>
typedef GtkStilloEasing FgEasing;
#define FG_LINEAR GTK_STILLO_EASE_LINEAR
#define FG_IN_CUBIC GTK_STILLO_EASE_IN_CUBIC
#define FG_OUT_CUBIC GTK_STILLO_EASE_OUT_CUBIC
#define FG_SMOOTHSTEP GTK_STILLO_EASE_SMOOTHSTEP
#else
typedef enum { FG_LINEAR, FG_IN_CUBIC, FG_OUT_CUBIC, FG_SMOOTHSTEP } FgEasing;
#endif

/* Progress is exactly one on completion, including an immediate reduced-motion finish.
 * A loop wraps before one and receives that final update when motion is disabled. */
typedef gboolean (*FgFrame)(GtkWidget *widget, double progress, gpointer data);
double fg_ease(FgEasing easing, double t);
void fg_animate(GtkWidget *widget, guint *tick, guint ms, FgEasing easing, gboolean repeat,
                FgFrame frame, gpointer data);
