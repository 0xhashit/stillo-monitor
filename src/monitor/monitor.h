/* Stillo System Monitor: processes and live graphs of the processor, memory, graphics card, disks and network. */
#pragma once
#include <gtk/gtk.h>

#define HISTORY 90 /* samples kept for each graph: three minutes at the default interval */

/* ---- One process, as read from /proc ---- */
typedef struct {
    int pid, ppid;
    guint uid;
    char state;
    int nice, threads;
    char *comm;     /* the kernel's name, at most 15 characters */
    char *name;     /* what the list shows */
    char *command;  /* the whole command line, or [comm] for kernel threads */
    char *exe;      /* basename of argv[0] */
    guint64 cpu_ticks;  /* user + system time */
    guint64 start_ticks;
    double cpu;     /* percent of one processor */
    guint64 rss, shared, swap;
    gboolean io_known;
    guint64 read_total, write_total;
    double read_rate, write_rate;
    gboolean gpu_known;
    double gpu;     /* percent of the graphics card */
    guint64 gpu_mem;
    int sockets, listening;
    char *ports;    /* listening ports, "22, 631" */
    gboolean kernel;
    guint generation;
} Proc;

/* ---- The whole machine ---- */
typedef struct {
    char *name;
    guint64 rx, tx, rx_packets, tx_packets;
    double rx_rate, tx_rate;
    gboolean up, wireless;
} Iface;

typedef struct {
    char *device, *mount, *fstype;
    guint64 size, used;
} Volume;

typedef struct {
    gboolean present;
    char *name, *driver;
    double util, mem_util;  /* percent */
    guint64 vram_total, vram_used;
    double temperature;     /* °C, < 0 when unknown */
    double power, power_limit; /* watts, < 0 when unknown */
    int clock_mhz, mem_clock_mhz, fan;  /* fan in percent, < 0 when unknown */
    int encoder, decoder;   /* percent, < 0 when unknown */
} Gpu;

typedef struct {
    /* processor */
    int cores;
    double cpu_user, cpu_system, cpu_idle, cpu_iowait; /* percent of all processors */
    double *core_load; /* per processor, percent */
    char *cpu_model;
    double cpu_mhz, cpu_temperature;
    double load1, load5, load15;
    guint64 uptime;
    int processes, threads, running;
    /* memory, bytes */
    guint64 mem_total, mem_used, mem_available, mem_cached, mem_buffers, mem_shared, mem_app, mem_kernel;
    guint64 swap_total, swap_used, zram_orig, zram_compr;
    double pressure_some, pressure_full; /* PSI avg10, percent */
    /* disks */
    double disk_read_rate, disk_write_rate, disk_read_ops, disk_write_ops; /* bytes/s and operations/s */
    guint64 disk_read_total, disk_write_total, disk_read_ops_total, disk_write_ops_total;
    GPtrArray *volumes; /* Volume */
    /* network */
    double net_rx_rate, net_tx_rate, net_rx_packets_rate, net_tx_packets_rate;
    guint64 net_rx_total, net_tx_total, net_rx_packets, net_tx_packets;
    GPtrArray *ifaces; /* Iface */
    Gpu gpu;
} System;

typedef enum { TAB_CPU, TAB_MEMORY, TAB_GPU, TAB_DISK, TAB_NETWORK, TABS } Tab;

/* sample.c */
void sample_init(void);
/* Reads everything; sockets are only counted when asked, since that walks every process's files. */
void sample_refresh(gboolean count_sockets);
System *sample_system(void);
GHashTable *sample_processes(void); /* pid → Proc */
guint sample_generation(void);
guint64 sample_boot_time(void);
long sample_ticks_per_second(void);
const char *sample_user_name(guint uid);
/* Parses the text of /proc/PID/stat; exposed for the test. */
gboolean sample_parse_stat(const char *text, Proc *p);
/* Turns the NUL-separated /proc/PID/cmdline into one line; exposed for the test. */
char *sample_join_cmdline(const char *data, gsize length);

/* gpu.c: NVIDIA through NVML (loaded at run time), others through sysfs */
void gpu_init(void);
void gpu_refresh(Gpu *gpu, GHashTable *processes, guint64 interval_us);

/* graph.c */
typedef enum { GRAPH_OVERLAY, GRAPH_STACKED, GRAPH_MIRROR } GraphMode;
typedef char *(*GraphFormat)(double value);
GtkWidget *graph_new(GraphMode mode, gboolean percent, int series);
void graph_set_format(GtkWidget *graph, GraphFormat format);
void graph_set_colors(GtkWidget *graph, const GdkRGBA *first, const GdkRGBA *second);
void graph_push(GtkWidget *graph, double first, double second);
void graph_set_max(GtkWidget *graph, double max); /* 0: scale to the largest value */
GtkWidget *ring_new(void);
void ring_set(GtkWidget *ring, double fraction, const char *text, const GdkRGBA *color);
GtkWidget *bars_new(void);
void bars_set(GtkWidget *bars, const double *values, int count, const GdkRGBA *color);
void graphics_set_animate(gboolean on);

/* format.c */
char *format_bytes(guint64 bytes);
char *format_rate(double bytes_per_second);
char *format_duration(double seconds);
char *format_number(guint64 n);

/* window.c */
GtkWidget *monitor_window_new(GtkApplication *app);
void monitor_window_select_tab(GtkWidget *window, Tab tab);

/* main.c */
extern GSettings *monitor_prefs, *interface_prefs;
gboolean desktop_is_dark(void);
void style_colors(GdkRGBA *accent, GdkRGBA *second, GdkRGBA *warn, GdkRGBA *danger);
