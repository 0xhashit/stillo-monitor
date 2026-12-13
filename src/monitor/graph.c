/* The drawings: history graphs, rings and per-processor bars, painted with Cairo.
 *
 * New samples slide in instead of jumping, and rings and bars ease to their new value; with animations off
 * (org.gnome.desktop.interface enable-animations) they change at once. Hovering a graph shows the values at
 * that moment. */
#include "monitor.h"
#include <math.h>
#include <string.h>

#define SLIDE_US 420000

static gboolean animate = TRUE;
void graphics_set_animate(gboolean on) { animate = on; }

static double ease_out(double t) {
    t = CLAMP(t, 0, 1);
    return 1 - pow(1 - t, 3);
}

static void rounded(cairo_t *cr, double x, double y, double w, double h, double r) {
    r = MIN(r, MIN(w, h) / 2);
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -G_PI / 2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, G_PI / 2);
    cairo_arc(cr, x + r, y + h - r, r, G_PI / 2, G_PI);
    cairo_arc(cr, x + r, y + r, r, G_PI, 3 * G_PI / 2);
    cairo_close_path(cr);
}

static void ink(GtkWidget *w, GdkRGBA *color) {
    GtkStyleContext *style = gtk_widget_get_style_context(w);
    gtk_style_context_get_color(style, gtk_style_context_get_state(style), color);
}

static void text_at(cairo_t *cr, GtkWidget *w, const char *text, double x, double y, double size, int weight,
                    double alpha, double align) {
    PangoLayout *layout = gtk_widget_create_pango_layout(w, text);
    PangoFontDescription *font = pango_font_description_copy(pango_context_get_font_description(
        gtk_widget_get_pango_context(w)));
    pango_font_description_set_absolute_size(font, size * PANGO_SCALE);
    pango_font_description_set_weight(font, weight);
    pango_layout_set_font_description(layout, font);
    PangoAttrList *attrs = pango_attr_list_new();
    pango_attr_list_insert(attrs, pango_attr_font_features_new("tnum"));
    pango_layout_set_attributes(layout, attrs);
    int tw, th;
    pango_layout_get_pixel_size(layout, &tw, &th);
    GdkRGBA c;
    ink(w, &c);
    cairo_set_source_rgba(cr, c.red, c.green, c.blue, c.alpha * alpha);
    cairo_move_to(cr, x - tw * align, y - th / 2.0);
    pango_cairo_show_layout(cr, layout);
    pango_attr_list_unref(attrs);
    pango_font_description_free(font);
    g_object_unref(layout);
}

/* ---- History graph ---- */

typedef struct {
    GraphMode mode;
    gboolean percent;
    int series;
    double values[2][HISTORY];
    int len;
    double max, scale; /* fixed maximum (0: automatic), and the scale shown now (eased) */
    GdkRGBA color[2];
    gint64 slide_start;
    double progress;
    guint tick;
    double hover_x;
    gboolean hovering;
    GraphFormat format;
} Graph;

static Graph *graph_of(GtkWidget *w) { return g_object_get_data(G_OBJECT(w), "graph"); }

static double nice_ceiling(double v) {
    if (v <= 0) return 1;
    double magnitude = pow(10, floor(log10(v)));
    double steps[] = {1, 2, 2.5, 5, 10};
    for (guint i = 0; i < G_N_ELEMENTS(steps); i++)
        if (v <= steps[i] * magnitude) return steps[i] * magnitude;
    return 10 * magnitude;
}

static double target_scale(Graph *g) {
    if (g->max > 0) return g->max;
    double top = 0;
    for (int s = 0; s < g->series; s++)
        for (int i = 0; i < g->len; i++) {
            double v = g->mode == GRAPH_STACKED ? g->values[0][i] + (g->series > 1 ? g->values[1][i] : 0)
                                                 : g->values[s][i];
            top = MAX(top, v);
        }
    /* Rates: never less than 100 KB/s, so a quiet link stays a flat line instead of noise. */
    return nice_ceiling(MAX(top * 1.1, g->percent ? 1 : 100 * 1024));
}

static void trace(cairo_t *cr, double *xs, double *ys, int n) {
    cairo_move_to(cr, xs[0], ys[0]);
    for (int i = 1; i < n; i++) {
        double mx = (xs[i - 1] + xs[i]) / 2;
        cairo_curve_to(cr, mx, ys[i - 1], mx, ys[i], xs[i], ys[i]);
    }
}

static void draw_series(cairo_t *cr, Graph *g, double x0, double step, double base, double height, double dir,
                        const double *low, const double *high, const GdkRGBA *c, double w, double offset) {
    int n = g->len;
    if (n < 1) return;
    double *xs = g_new(double, n + 1), *top = g_new(double, n + 1), *bottom = g_new(double, n + 1);
    for (int i = 0; i < n; i++) {
        xs[i] = x0 + w - (n - 1 - i) * step + offset;
        top[i] = base - dir * CLAMP(high[i] / g->scale, 0, 1) * height;
        bottom[i] = low ? base - dir * CLAMP(low[i] / g->scale, 0, 1) * height : base;
    }
    if (n == 1) { xs[1] = xs[0]; xs[0] -= step; top[1] = top[0]; bottom[1] = bottom[0]; n = 2; }
    /* the filled area */
    trace(cr, xs, top, n);
    if (low) {
        cairo_line_to(cr, xs[n - 1], bottom[n - 1]);
        for (int i = n - 2; i >= 0; i--) {
            double mx = (xs[i + 1] + xs[i]) / 2;
            cairo_curve_to(cr, mx, bottom[i + 1], mx, bottom[i], xs[i], bottom[i]);
        }
    } else {
        cairo_line_to(cr, xs[n - 1], base);
        cairo_line_to(cr, xs[0], base);
    }
    cairo_close_path(cr);
    cairo_pattern_t *fill = cairo_pattern_create_linear(0, base - dir * height, 0, base);
    cairo_pattern_add_color_stop_rgba(fill, 0, c->red, c->green, c->blue, 0.42);
    cairo_pattern_add_color_stop_rgba(fill, 1, c->red, c->green, c->blue, 0.06);
    cairo_set_source(cr, fill);
    cairo_fill(cr);
    cairo_pattern_destroy(fill);
    /* the line on top */
    trace(cr, xs, top, n);
    cairo_set_source_rgba(cr, c->red, c->green, c->blue, 1);
    cairo_set_line_width(cr, 1.7);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_stroke(cr);
    g_free(xs); g_free(top); g_free(bottom);
}

static gboolean graph_draw(GtkWidget *w, cairo_t *cr, gpointer unused) {
    (void)unused;
    Graph *g = graph_of(w);
    double width = gtk_widget_get_allocated_width(w), height = gtk_widget_get_allocated_height(w);
    GdkRGBA fg;
    ink(w, &fg);
    /* the well */
    rounded(cr, 0.5, 0.5, width - 1, height - 1, 10);
    cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.045);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.09);
    cairo_set_line_width(cr, 1);
    cairo_stroke_preserve(cr);
    cairo_clip(cr);

    double pad_top = 6, pad_bottom = 6;
    double plot_h = height - pad_top - pad_bottom;
    gboolean mirror = g->mode == GRAPH_MIRROR && g->series > 1;
    double base = mirror ? pad_top + plot_h / 2 : height - pad_bottom;
    double half = mirror ? plot_h / 2 - 1 : plot_h;
    /* grid */
    cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.07);
    cairo_set_line_width(cr, 1);
    for (int i = 1; i < 4; i++) {
        double y = floor(pad_top + plot_h * i / 4) + 0.5;
        cairo_move_to(cr, 0, y);
        cairo_line_to(cr, width, y);
    }
    cairo_stroke(cr);
    if (mirror) {
        cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.16);
        cairo_move_to(cr, 0, floor(base) + 0.5);
        cairo_line_to(cr, width, floor(base) + 0.5);
        cairo_stroke(cr);
    }

    double step = width / (HISTORY - 1);
    double offset = (1 - g->progress) * step;
    if (g->mode == GRAPH_STACKED && g->series > 1) {
        double *sum = g_new(double, MAX(g->len, 1));
        for (int i = 0; i < g->len; i++) sum[i] = g->values[0][i] + g->values[1][i];
        draw_series(cr, g, 0, step, base, half, 1, g->values[0], sum, &g->color[1], width, offset);
        draw_series(cr, g, 0, step, base, half, 1, NULL, g->values[0], &g->color[0], width, offset);
        g_free(sum);
    } else {
        draw_series(cr, g, 0, step, base, half, 1, NULL, g->values[0], &g->color[0], width, offset);
        if (g->series > 1)
            draw_series(cr, g, 0, step, base, half, mirror ? -1 : 1, NULL, g->values[1], &g->color[1], width, offset);
    }

    /* the scale of an automatic graph */
    if (g->max <= 0 && g->format) {
        g_autofree char *top = g->format(g->scale);
        text_at(cr, w, top, width - 8, pad_top + 7, 9.5, PANGO_WEIGHT_MEDIUM, 0.5, 1);
    }

    /* the values under the pointer */
    if (g->hovering && g->len > 0) {
        int i = g->len - 1 - (int)lround((width + offset - g->hover_x) / step);
        if (i >= 0 && i < g->len) {
            double x = width - (g->len - 1 - i) * step + offset;
            cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.35);
            cairo_move_to(cr, floor(x) + 0.5, 0);
            cairo_line_to(cr, floor(x) + 0.5, height);
            cairo_stroke(cr);
            GString *label = g_string_new(NULL);
            for (int s = 0; s < g->series; s++) {
                g_autofree char *v = g->format ? g->format(g->values[s][i]) : g_strdup_printf("%.0f", g->values[s][i]);
                g_string_append_printf(label, "%s%s", s ? "   " : "", v);
            }
            PangoLayout *layout = gtk_widget_create_pango_layout(w, label->str);
            int tw, th;
            pango_layout_get_pixel_size(layout, &tw, &th);
            g_object_unref(layout);
            double bx = CLAMP(x - tw / 2.0 - 8, 4, width - tw - 20), by = height - th - 14;
            rounded(cr, bx, by, tw + 16, th + 6, (th + 6) / 2.0);
            cairo_set_source_rgba(cr, 0.1, 0.1, 0.11, 0.86);
            cairo_fill(cr);
            PangoLayout *pill = gtk_widget_create_pango_layout(w, label->str);
            cairo_set_source_rgba(cr, 1, 1, 1, 0.95);
            cairo_move_to(cr, bx + 8, by + 3);
            pango_cairo_show_layout(cr, pill);
            g_object_unref(pill);
            g_string_free(label, TRUE);
        }
    }
    return FALSE;
}

static gboolean graph_tick(GtkWidget *w, GdkFrameClock *clock, gpointer unused) {
    (void)unused;
    Graph *g = graph_of(w);
    gint64 now = gdk_frame_clock_get_frame_time(clock);
    g->progress = ease_out((double)(now - g->slide_start) / SLIDE_US);
    double target = target_scale(g);
    g->scale += (target - g->scale) * 0.18;
    if (fabs(target - g->scale) < target * 0.002) g->scale = target;
    gtk_widget_queue_draw(w);
    if (g->progress >= 1 && g->scale == target) {
        g->tick = 0;
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

static gboolean graph_motion(GtkWidget *w, GdkEventMotion *e, gpointer unused) {
    (void)unused;
    Graph *g = graph_of(w);
    g->hover_x = e->x;
    g->hovering = TRUE;
    gtk_widget_queue_draw(w);
    return FALSE;
}

static gboolean graph_leave(GtkWidget *w, GdkEventCrossing *e, gpointer unused) {
    (void)e; (void)unused;
    graph_of(w)->hovering = FALSE;
    gtk_widget_queue_draw(w);
    return FALSE;
}

GtkWidget *graph_new(GraphMode mode, gboolean percent, int series) {
    GtkWidget *w = gtk_drawing_area_new();
    Graph *g = g_new0(Graph, 1);
    g->mode = mode;
    g->percent = percent;
    g->series = CLAMP(series, 1, 2);
    g->max = percent ? 100 : 0;
    g->scale = percent ? 100 : 100 * 1024;
    g->progress = 1;
    g_object_set_data_full(G_OBJECT(w), "graph", g, g_free);
    gtk_widget_add_events(w, GDK_POINTER_MOTION_MASK | GDK_LEAVE_NOTIFY_MASK);
    gtk_widget_set_size_request(w, 160, 90);
    gtk_style_context_add_class(gtk_widget_get_style_context(w), "graph");
    g_signal_connect(w, "draw", G_CALLBACK(graph_draw), NULL);
    g_signal_connect(w, "motion-notify-event", G_CALLBACK(graph_motion), NULL);
    g_signal_connect(w, "leave-notify-event", G_CALLBACK(graph_leave), NULL);
    return w;
}

void graph_set_colors(GtkWidget *w, const GdkRGBA *first, const GdkRGBA *second) {
    Graph *g = graph_of(w);
    if (first) g->color[0] = *first;
    if (second) g->color[1] = *second;
    gtk_widget_queue_draw(w);
}

void graph_set_max(GtkWidget *w, double max) { graph_of(w)->max = max; }
void graph_set_format(GtkWidget *w, GraphFormat format) { graph_of(w)->format = format; }

void graph_push(GtkWidget *w, double first, double second) {
    Graph *g = graph_of(w);
    if (g->len == HISTORY) {
        for (int s = 0; s < 2; s++) memmove(g->values[s], g->values[s] + 1, (HISTORY - 1) * sizeof(double));
        g->len--;
    }
    g->values[0][g->len] = first;
    g->values[1][g->len] = second;
    g->len++;
    GdkFrameClock *clock = gtk_widget_get_frame_clock(w);
    if (animate && clock && gtk_widget_get_mapped(w)) {
        g->slide_start = gdk_frame_clock_get_frame_time(clock);
        g->progress = 0;
        if (!g->tick) g->tick = gtk_widget_add_tick_callback(w, graph_tick, NULL, NULL);
    } else {
        g->progress = 1;
        g->scale = target_scale(g);
        gtk_widget_queue_draw(w);
    }
}

/* ---- Ring ---- */

typedef struct {
    double value, target, from;
    gint64 start;
    char *text;
    GdkRGBA color;
    guint tick;
} Ring;

static Ring *ring_of(GtkWidget *w) { return g_object_get_data(G_OBJECT(w), "ring"); }

static void ring_free(gpointer data) {
    Ring *r = data;
    g_free(r->text);
    g_free(r);
}

static gboolean ring_draw(GtkWidget *w, cairo_t *cr, gpointer unused) {
    (void)unused;
    Ring *r = ring_of(w);
    double width = gtk_widget_get_allocated_width(w), height = gtk_widget_get_allocated_height(w);
    double size = MIN(width, height), thickness = MAX(7, size * 0.1);
    double cx = width / 2, cy = height / 2, radius = size / 2 - thickness / 2 - 1;
    GdkRGBA fg;
    ink(w, &fg);
    cairo_set_line_width(cr, thickness);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_arc(cr, cx, cy, radius, 0, 2 * G_PI);
    cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.09);
    cairo_stroke(cr);
    double v = CLAMP(r->value, 0, 1);
    if (v > 0.002) {
        double a0 = -G_PI / 2, a1 = a0 + v * 2 * G_PI;
        cairo_pattern_t *p = cairo_pattern_create_linear(cx - radius, cy - radius, cx + radius, cy + radius);
        GdkRGBA c = r->color;
        cairo_pattern_add_color_stop_rgba(p, 0, MIN(1, c.red + 0.18), MIN(1, c.green + 0.18), MIN(1, c.blue + 0.1), 1);
        cairo_pattern_add_color_stop_rgba(p, 1, c.red, c.green, c.blue, 1);
        cairo_arc(cr, cx, cy, radius, a0, a1);
        cairo_set_source(cr, p);
        cairo_stroke(cr);
        cairo_pattern_destroy(p);
    }
    if (r->text) text_at(cr, w, r->text, cx, cy, MAX(12, size * 0.2), PANGO_WEIGHT_BOLD, 1, 0.5);
    return FALSE;
}

static gboolean ring_tick(GtkWidget *w, GdkFrameClock *clock, gpointer unused) {
    (void)unused;
    Ring *r = ring_of(w);
    double t = ease_out((double)(gdk_frame_clock_get_frame_time(clock) - r->start) / SLIDE_US);
    r->value = r->from + (r->target - r->from) * t;
    gtk_widget_queue_draw(w);
    if (t >= 1) { r->tick = 0; return G_SOURCE_REMOVE; }
    return G_SOURCE_CONTINUE;
}

GtkWidget *ring_new(void) {
    GtkWidget *w = gtk_drawing_area_new();
    g_object_set_data_full(G_OBJECT(w), "ring", g_new0(Ring, 1), ring_free);
    gtk_widget_set_size_request(w, 84, 84);
    g_signal_connect(w, "draw", G_CALLBACK(ring_draw), NULL);
    return w;
}

void ring_set(GtkWidget *w, double fraction, const char *text, const GdkRGBA *color) {
    Ring *r = ring_of(w);
    g_free(r->text);
    r->text = g_strdup(text);
    if (color) r->color = *color;
    r->from = r->value;
    r->target = fraction;
    GdkFrameClock *clock = gtk_widget_get_frame_clock(w);
    if (animate && clock && gtk_widget_get_mapped(w)) {
        r->start = gdk_frame_clock_get_frame_time(clock);
        if (!r->tick) r->tick = gtk_widget_add_tick_callback(w, ring_tick, NULL, NULL);
    } else {
        r->value = fraction;
    }
    gtk_widget_queue_draw(w);
}

/* ---- Per-processor bars ---- */

typedef struct {
    double *value, *target, *from;
    int count;
    gint64 start;
    GdkRGBA color;
    guint tick;
} Bars;

static Bars *bars_of(GtkWidget *w) { return g_object_get_data(G_OBJECT(w), "bars"); }

static void bars_free(gpointer data) {
    Bars *b = data;
    g_free(b->value); g_free(b->target); g_free(b->from);
    g_free(b);
}

static gboolean bars_draw(GtkWidget *w, cairo_t *cr, gpointer unused) {
    (void)unused;
    Bars *b = bars_of(w);
    if (!b->count) return FALSE;
    double width = gtk_widget_get_allocated_width(w), height = gtk_widget_get_allocated_height(w);
    /* One row when the bars stay wide enough, two rows for many processors. */
    int rows = width / b->count < 7 ? 2 : 1;
    int per_row = (b->count + rows - 1) / rows;
    double gap = 3, row_gap = 8;
    double bw = (width - gap * (per_row - 1)) / per_row;
    double bh = (height - row_gap * (rows - 1)) / rows;
    GdkRGBA fg;
    ink(w, &fg);
    for (int i = 0; i < b->count; i++) {
        int row = i / per_row, col = i % per_row;
        double x = col * (bw + gap), y = row * (bh + row_gap);
        rounded(cr, x, y, bw, bh, MIN(3, bw / 2));
        cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.07);
        cairo_fill(cr);
        double v = CLAMP(b->value[i] / 100, 0, 1);
        if (v > 0.01) {
            double fh = MAX(bw < 6 ? 2 : 3, bh * v);
            rounded(cr, x, y + bh - fh, bw, fh, MIN(3, bw / 2));
            cairo_set_source_rgba(cr, b->color.red, b->color.green, b->color.blue, 0.55 + 0.45 * v);
            cairo_fill(cr);
        }
    }
    return FALSE;
}

static gboolean bars_tick(GtkWidget *w, GdkFrameClock *clock, gpointer unused) {
    (void)unused;
    Bars *b = bars_of(w);
    double t = ease_out((double)(gdk_frame_clock_get_frame_time(clock) - b->start) / SLIDE_US);
    for (int i = 0; i < b->count; i++) b->value[i] = b->from[i] + (b->target[i] - b->from[i]) * t;
    gtk_widget_queue_draw(w);
    if (t >= 1) { b->tick = 0; return G_SOURCE_REMOVE; }
    return G_SOURCE_CONTINUE;
}

GtkWidget *bars_new(void) {
    GtkWidget *w = gtk_drawing_area_new();
    g_object_set_data_full(G_OBJECT(w), "bars", g_new0(Bars, 1), bars_free);
    gtk_widget_set_size_request(w, 120, 60);
    g_signal_connect(w, "draw", G_CALLBACK(bars_draw), NULL);
    return w;
}

void bars_set(GtkWidget *w, const double *values, int count, const GdkRGBA *color) {
    Bars *b = bars_of(w);
    if (b->count != count) {
        g_free(b->value); g_free(b->target); g_free(b->from);
        b->value = g_new0(double, count); b->target = g_new0(double, count); b->from = g_new0(double, count);
        b->count = count;
    }
    if (color) b->color = *color;
    memcpy(b->from, b->value, count * sizeof(double));
    memcpy(b->target, values, count * sizeof(double));
    GdkFrameClock *clock = gtk_widget_get_frame_clock(w);
    if (animate && clock && gtk_widget_get_mapped(w)) {
        b->start = gdk_frame_clock_get_frame_time(clock);
        if (!b->tick) b->tick = gtk_widget_add_tick_callback(w, bars_tick, NULL, NULL);
    } else {
        memcpy(b->value, values, count * sizeof(double));
    }
    gtk_widget_queue_draw(w);
}
