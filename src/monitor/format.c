/* Numbers as people read them: sizes in KB, MB and GB (of 1024), rates per second, CPU time. */
#include "monitor.h"

char *format_bytes(guint64 bytes) {
    static const char *const units[] = {"bytes", "KB", "MB", "GB", "TB", "PB"};
    if (bytes < 1024) return g_strdup_printf("%" G_GUINT64_FORMAT " %s", bytes, bytes == 1 ? "byte" : "bytes");
    double value = bytes;
    guint unit = 0;
    while (value >= 1024 && unit + 1 < G_N_ELEMENTS(units)) { value /= 1024; unit++; }
    return g_strdup_printf(value >= 100 ? "%.0f %s" : value >= 10 ? "%.1f %s" : "%.2f %s", value, units[unit]);
}

char *format_rate(double bytes_per_second) {
    if (bytes_per_second < 1) return g_strdup("0 KB/s");
    if (bytes_per_second < 1024) return g_strdup_printf("%.0f B/s", bytes_per_second);
    g_autofree char *size = format_bytes((guint64)bytes_per_second);
    return g_strdup_printf("%s/s", size);
}

char *format_duration(double seconds) {
    guint64 whole = (guint64)seconds;
    guint64 h = whole / 3600, m = whole / 60 % 60;
    double s = seconds - (double)(h * 3600 + m * 60);
    if (h) return g_strdup_printf("%" G_GUINT64_FORMAT ":%02" G_GUINT64_FORMAT ":%05.2f", h, m, s);
    return g_strdup_printf("%" G_GUINT64_FORMAT ":%05.2f", m, s);
}

char *format_number(guint64 n) {
    return g_strdup_printf("%'" G_GUINT64_FORMAT, n);
}
