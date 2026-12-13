#define _GNU_SOURCE
/* Reading the machine: processes from /proc, and the processor, memory, disks and network as totals.
 *
 * Everything is read on the main loop each interval; a few hundred processes take a few milliseconds. Values that
 * another user's process keeps private (disk traffic, open sockets) are marked unknown instead of zero. */
#include "monitor.h"
#include <dirent.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#define PF_KTHREAD 0x00200000

static GHashTable *processes; /* pid → Proc */
static GHashTable *users;     /* uid → name */
static System sys;
static guint generation;
static gint64 last_time;
static long ticks_per_second;
static guint64 boot_time;
static char *temperature_path;

/* Totals from the previous sample, for rates. */
static guint64 *prev_core_total, *prev_core_idle;
static guint64 prev_total, prev_user, prev_system, prev_idle, prev_iowait;
static guint64 prev_disk_read, prev_disk_write, prev_disk_read_ops, prev_disk_write_ops;
static guint64 prev_rx, prev_tx, prev_rx_packets, prev_tx_packets;
static GHashTable *prev_iface; /* name → guint64[2] */
static gboolean have_previous;

static void proc_free(gpointer data) {
    Proc *p = data;
    g_free(p->comm); g_free(p->name); g_free(p->command); g_free(p->exe); g_free(p->ports);
    g_free(p);
}

static void iface_free(gpointer data) {
    Iface *i = data;
    g_free(i->name);
    g_free(i);
}

static void volume_free(gpointer data) {
    Volume *v = data;
    g_free(v->device); g_free(v->mount); g_free(v->fstype);
    g_free(v);
}

System *sample_system(void) { return &sys; }
GHashTable *sample_processes(void) { return processes; }
guint sample_generation(void) { return generation; }
guint64 sample_boot_time(void) { return boot_time; }
long sample_ticks_per_second(void) { return ticks_per_second; }

const char *sample_user_name(guint uid) {
    const char *known = g_hash_table_lookup(users, GUINT_TO_POINTER(uid));
    if (known) return known;
    struct passwd *pw = getpwuid(uid);
    char *name = pw ? g_strdup(pw->pw_name) : g_strdup_printf("%u", uid);
    g_hash_table_insert(users, GUINT_TO_POINTER(uid), name);
    return name;
}

static char *read_text(const char *path) {
    char *text = NULL;
    return g_file_get_contents(path, &text, NULL, NULL) ? text : NULL;
}

static guint64 read_u64(const char *path) {
    g_autofree char *text = read_text(path);
    return text ? g_ascii_strtoull(text, NULL, 10) : 0;
}

/* ---- Processes ---- */

gboolean sample_parse_stat(const char *text, Proc *p) {
    /* "pid (comm) state ppid …": the name may hold spaces and brackets, so it ends at the last ')'. */
    const char *open = strchr(text, '(');
    const char *close = strrchr(text, ')');
    if (!open || !close || close < open) return FALSE;
    p->pid = atoi(text);
    g_free(p->comm);
    p->comm = g_strndup(open + 1, close - open - 1);
    char state;
    int ppid;
    unsigned long flags, utime, stime;
    long nice, threads;
    unsigned long long start;
    int n = sscanf(close + 2, "%c %d %*d %*d %*d %*d %lu %*u %*u %*u %*u %lu %lu %*d %*d %*d %ld %ld %*d %llu",
                   &state, &ppid, &flags, &utime, &stime, &nice, &threads, &start);
    if (n != 8) return FALSE;
    p->state = state;
    p->ppid = ppid;
    p->kernel = (flags & PF_KTHREAD) != 0;
    p->cpu_ticks = (guint64)utime + stime;
    p->nice = (int)nice;
    p->threads = (int)threads;
    p->start_ticks = start;
    return TRUE;
}

char *sample_join_cmdline(const char *data, gsize length) {
    while (length > 0 && data[length - 1] == '\0') length--;
    if (length == 0) return NULL;
    char *line = g_malloc(length + 1);
    memcpy(line, data, length);
    line[length] = '\0';
    for (gsize i = 0; i < length; i++)
        if (line[i] == '\0' || line[i] == '\n') line[i] = ' ';
    return line;
}

static void read_status(Proc *p, const char *dir) {
    g_autofree char *path = g_build_filename(dir, "status", NULL);
    g_autofree char *text = read_text(path);
    p->rss = p->shared = p->swap = 0;
    if (!text) return;
    guint64 anon = 0, file = 0, shmem = 0;
    for (char *line = text; line && *line;) {
        char *next = strchr(line, '\n');
        if (next) *next++ = '\0';
        if (g_str_has_prefix(line, "Uid:")) p->uid = (guint)strtoul(line + 4, NULL, 10);
        else if (g_str_has_prefix(line, "RssAnon:")) anon = g_ascii_strtoull(line + 8, NULL, 10) * 1024;
        else if (g_str_has_prefix(line, "RssFile:")) file = g_ascii_strtoull(line + 8, NULL, 10) * 1024;
        else if (g_str_has_prefix(line, "RssShmem:")) shmem = g_ascii_strtoull(line + 9, NULL, 10) * 1024;
        else if (g_str_has_prefix(line, "VmSwap:")) p->swap = g_ascii_strtoull(line + 7, NULL, 10) * 1024;
        line = next;
    }
    /* Memory is what the process holds for itself; shared is what it maps from files and shared memory. */
    p->rss = anon;
    p->shared = file + shmem;
}

static void read_io(Proc *p, const char *dir, double seconds) {
    g_autofree char *path = g_build_filename(dir, "io", NULL);
    g_autofree char *text = read_text(path);
    if (!text) {
        p->io_known = FALSE;
        p->read_rate = p->write_rate = 0;
        return;
    }
    guint64 r = 0, w = 0;
    char *at = strstr(text, "read_bytes:");
    if (at) r = g_ascii_strtoull(at + 11, NULL, 10);
    at = strstr(text, "\nwrite_bytes:");
    if (at) w = g_ascii_strtoull(at + 13, NULL, 10);
    if (p->io_known && seconds > 0) {
        p->read_rate = r >= p->read_total ? (r - p->read_total) / seconds : 0;
        p->write_rate = w >= p->write_total ? (w - p->write_total) / seconds : 0;
    }
    p->read_total = r;
    p->write_total = w;
    p->io_known = TRUE;
}

static void read_name(Proc *p, const char *dir) {
    if (p->command) return; /* a process's command line does not change once it is running (mostly) */
    g_autofree char *path = g_build_filename(dir, "cmdline", NULL);
    g_autofree char *data = NULL;
    gsize length = 0;
    if (g_file_get_contents(path, &data, &length, NULL)) p->command = sample_join_cmdline(data, length);
    if (!p->command) {
        p->command = g_strdup_printf("[%s]", p->comm);
        p->name = g_strdup(p->comm);
        return;
    }
    /* argv[0] gives the whole name when the kernel's is cut at 15 characters. */
    gsize first = strcspn(data, " ");
    g_autofree char *argv0 = g_strndup(data, MIN(first, strlen(data)));
    p->exe = g_path_get_basename(argv0);
    if (strlen(p->comm) >= 15 && g_str_has_prefix(p->exe, p->comm)) p->name = g_strdup(p->exe);
    else p->name = g_strdup(p->comm);
}

/* ---- Sockets: inode → listening port ---- */

static GHashTable *socket_ports; /* inode → port + 1 when listening, 0 otherwise */

static void read_sockets(const char *file, gboolean tcp) {
    g_autofree char *text = read_text(file);
    if (!text) return;
    char **lines = g_strsplit(text, "\n", -1);
    for (guint i = 1; lines[i]; i++) {
        unsigned int local_port = 0, state = 0;
        char local[64], remote[64];
        unsigned long inode = 0;
        if (sscanf(lines[i], " %*d: %63s %63s %x %*s %*s %*s %*d %*d %lu", local, remote, &state, &inode) != 4)
            continue;
        char *colon = strrchr(local, ':');
        if (colon) local_port = (unsigned)strtoul(colon + 1, NULL, 16);
        /* TCP 0A is LISTEN; an unconnected UDP socket (07) bound to a port waits for anyone. */
        gboolean listening = tcp ? state == 0x0A : state == 0x07 && strstr(remote, ":0000") != NULL;
        g_hash_table_insert(socket_ports, GSIZE_TO_POINTER(inode), GUINT_TO_POINTER(listening ? local_port + 1 : 0));
    }
    g_strfreev(lines);
}

static int compare_ports(gconstpointer a, gconstpointer b) {
    return (int)GPOINTER_TO_UINT(*(gpointer *)a) - (int)GPOINTER_TO_UINT(*(gpointer *)b);
}

static void count_sockets(Proc *p, const char *dir) {
    g_autofree char *fd_dir = g_build_filename(dir, "fd", NULL);
    DIR *d = opendir(fd_dir);
    g_clear_pointer(&p->ports, g_free);
    if (!d) {
        p->sockets = p->listening = -1;
        return;
    }
    p->sockets = p->listening = 0;
    g_autoptr(GPtrArray) ports = g_ptr_array_new();
    struct dirent *e;
    char link[64], target[64];
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        g_snprintf(link, sizeof link, "%s/%s", fd_dir, e->d_name);
        ssize_t n = readlink(link, target, sizeof target - 1);
        if (n <= 0) continue;
        target[n] = '\0';
        if (!g_str_has_prefix(target, "socket:[")) continue;
        gsize inode = (gsize)g_ascii_strtoull(target + 8, NULL, 10);
        gpointer value;
        if (!g_hash_table_lookup_extended(socket_ports, GSIZE_TO_POINTER(inode), NULL, &value)) continue;
        p->sockets++;
        guint port = GPOINTER_TO_UINT(value);
        if (port) {
            p->listening++;
            if (!g_ptr_array_find(ports, GUINT_TO_POINTER(port - 1), NULL)) g_ptr_array_add(ports, GUINT_TO_POINTER(port - 1));
        }
    }
    closedir(d);
    if (ports->len) {
        g_ptr_array_sort(ports, compare_ports);
        GString *text = g_string_new(NULL);
        for (guint i = 0; i < ports->len && i < 6; i++)
            g_string_append_printf(text, "%s%u", i ? ", " : "", GPOINTER_TO_UINT(ports->pdata[i]));
        if (ports->len > 6) g_string_append(text, ", …");
        p->ports = g_string_free(text, FALSE);
    }
}

static void read_processes(double seconds, gboolean sockets) {
    if (sockets) {
        socket_ports = g_hash_table_new(NULL, NULL);
        read_sockets("/proc/net/tcp", TRUE);
        read_sockets("/proc/net/tcp6", TRUE);
        read_sockets("/proc/net/udp", FALSE);
        read_sockets("/proc/net/udp6", FALSE);
    }
    DIR *d = opendir("/proc");
    if (!d) return;
    struct dirent *e;
    char dir[64];
    sys.processes = sys.threads = 0;
    while ((e = readdir(d))) {
        if (e->d_name[0] < '1' || e->d_name[0] > '9') continue;
        int pid = atoi(e->d_name);
        g_snprintf(dir, sizeof dir, "/proc/%d", pid);
        g_autofree char *stat_path = g_build_filename(dir, "stat", NULL);
        g_autofree char *stat_text = read_text(stat_path);
        if (!stat_text) continue;
        Proc *p = g_hash_table_lookup(processes, GINT_TO_POINTER(pid));
        gboolean fresh = p == NULL;
        if (fresh) p = g_new0(Proc, 1);
        guint64 old_ticks = p->cpu_ticks, old_start = p->start_ticks;
        if (!sample_parse_stat(stat_text, p)) {
            if (fresh) proc_free(p);
            continue;
        }
        if (!fresh && old_start != p->start_ticks) {
            /* The pid was reused by a new process. */
            g_clear_pointer(&p->command, g_free); g_clear_pointer(&p->name, g_free); g_clear_pointer(&p->exe, g_free);
            p->io_known = FALSE;
            old_ticks = p->cpu_ticks;
            fresh = TRUE;
        }
        p->cpu = !fresh && seconds > 0 && p->cpu_ticks >= old_ticks
                     ? (p->cpu_ticks - old_ticks) * 100.0 / (seconds * ticks_per_second) : 0;
        read_status(p, dir);
        read_name(p, dir);
        if (!p->kernel) read_io(p, dir, fresh ? 0 : seconds);
        if (sockets && !p->kernel) count_sockets(p, dir);
        else if (!sockets) { p->sockets = p->listening = -1; g_clear_pointer(&p->ports, g_free); }
        p->generation = generation;
        if (fresh && !g_hash_table_contains(processes, GINT_TO_POINTER(pid)))
            g_hash_table_insert(processes, GINT_TO_POINTER(pid), p);
        sys.processes++;
        sys.threads += p->threads;
    }
    closedir(d);
    /* Forget processes that ended. */
    GHashTableIter iter;
    gpointer key, value;
    g_hash_table_iter_init(&iter, processes);
    while (g_hash_table_iter_next(&iter, &key, &value))
        if (((Proc *)value)->generation != generation) g_hash_table_iter_remove(&iter);
    if (sockets) g_clear_pointer(&socket_ports, g_hash_table_destroy);
}

/* ---- Processor ---- */

static void read_cpu(void) {
    g_autofree char *text = read_text("/proc/stat");
    if (!text) return;
    char **lines = g_strsplit(text, "\n", -1);
    int core = 0;
    for (guint i = 0; lines[i]; i++) {
        unsigned long long user, nice, system, idle, iowait, irq, softirq, steal;
        if (g_str_has_prefix(lines[i], "cpu")) {
            char label[16];
            if (sscanf(lines[i], "%15s %llu %llu %llu %llu %llu %llu %llu %llu", label, &user, &nice, &system, &idle,
                       &iowait, &irq, &softirq, &steal) != 9) continue;
            guint64 total = user + nice + system + idle + iowait + irq + softirq + steal;
            guint64 idle_all = idle + iowait;
            if (g_str_equal(label, "cpu")) {
                guint64 dt = total - prev_total;
                if (have_previous && dt > 0) {
                    sys.cpu_user = (user + nice - prev_user) * 100.0 / dt;
                    sys.cpu_system = (system + irq + softirq + steal - prev_system) * 100.0 / dt;
                    sys.cpu_idle = (idle - prev_idle) * 100.0 / dt;
                    sys.cpu_iowait = (iowait - prev_iowait) * 100.0 / dt;
                }
                prev_total = total; prev_user = user + nice; prev_system = system + irq + softirq + steal;
                prev_idle = idle; prev_iowait = iowait;
            } else if (core < sys.cores) {
                guint64 dt = total - prev_core_total[core];
                sys.core_load[core] = have_previous && dt > 0
                    ? 100.0 - (idle_all - prev_core_idle[core]) * 100.0 / dt : 0;
                sys.core_load[core] = CLAMP(sys.core_load[core], 0, 100);
                prev_core_total[core] = total;
                prev_core_idle[core] = idle_all;
                core++;
            }
        } else if (g_str_has_prefix(lines[i], "procs_running ")) {
            sys.running = atoi(lines[i] + 14);
        }
    }
    g_strfreev(lines);

    g_autofree char *loadavg = read_text("/proc/loadavg");
    if (loadavg) {
        char **parts = g_strsplit(loadavg, " ", 4);
        if (g_strv_length(parts) >= 3) {
            sys.load1 = g_ascii_strtod(parts[0], NULL);
            sys.load5 = g_ascii_strtod(parts[1], NULL);
            sys.load15 = g_ascii_strtod(parts[2], NULL);
        }
        g_strfreev(parts);
    }
    g_autofree char *uptime = read_text("/proc/uptime");
    if (uptime) sys.uptime = (guint64)g_ascii_strtod(uptime, NULL);

    double mhz = 0;
    int counted = 0;
    for (int c = 0; c < sys.cores; c++) {
        char path[96];
        g_snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", c);
        guint64 khz = read_u64(path);
        if (khz) { mhz += khz / 1000.0; counted++; }
    }
    sys.cpu_mhz = counted ? mhz / counted : 0;
    sys.cpu_temperature = -1;
    if (temperature_path) {
        g_autofree char *t = read_text(temperature_path);
        if (t) sys.cpu_temperature = g_ascii_strtod(t, NULL) / 1000.0;
    }
}

static char *find_temperature(void) {
    static const char *const drivers[] = {"coretemp", "k10temp", "zenpower", "cpu_thermal", "soc_thermal", NULL};
    g_autoptr(GDir) dir = g_dir_open("/sys/class/hwmon", 0, NULL);
    const char *entry;
    while (dir && (entry = g_dir_read_name(dir))) {
        g_autofree char *name_file = g_build_filename("/sys/class/hwmon", entry, "name", NULL);
        g_autofree char *name = read_text(name_file);
        if (!name || !g_strv_contains(drivers, g_strstrip(name))) continue;
        char *input = g_build_filename("/sys/class/hwmon", entry, "temp1_input", NULL);
        if (g_file_test(input, G_FILE_TEST_EXISTS)) return input;
        g_free(input);
    }
    g_autoptr(GDir) zones = g_dir_open("/sys/class/thermal", 0, NULL);
    while (zones && (entry = g_dir_read_name(zones))) {
        if (!g_str_has_prefix(entry, "thermal_zone")) continue;
        g_autofree char *type_file = g_build_filename("/sys/class/thermal", entry, "type", NULL);
        g_autofree char *type = read_text(type_file);
        if (!type) continue;
        g_strstrip(type);
        if (g_str_equal(type, "x86_pkg_temp") || g_str_has_prefix(type, "cpu") || g_str_has_prefix(type, "soc"))
            return g_build_filename("/sys/class/thermal", entry, "temp", NULL);
    }
    return NULL;
}

/* ---- Memory ---- */

static void read_memory(void) {
    g_autofree char *text = read_text("/proc/meminfo");
    if (!text) return;
    guint64 total = 0, available = 0, buffers = 0, cached = 0, reclaimable = 0, shmem = 0, anon = 0;
    guint64 unreclaimable = 0, stack = 0, tables = 0, swap_total = 0, swap_free = 0;
    static const struct { const char *key; gsize offset; } keys[] = {
        {"MemTotal:", 0}, {"MemAvailable:", 1}, {"Buffers:", 2}, {"Cached:", 3}, {"SReclaimable:", 4},
        {"Shmem:", 5}, {"AnonPages:", 6}, {"SUnreclaim:", 7}, {"KernelStack:", 8}, {"PageTables:", 9},
        {"SwapTotal:", 10}, {"SwapFree:", 11}};
    guint64 *slots[] = {&total, &available, &buffers, &cached, &reclaimable, &shmem, &anon, &unreclaimable,
                        &stack, &tables, &swap_total, &swap_free};
    for (char *line = text; line && *line;) {
        char *next = strchr(line, '\n');
        if (next) *next++ = '\0';
        for (guint k = 0; k < G_N_ELEMENTS(keys); k++)
            if (g_str_has_prefix(line, keys[k].key)) {
                *slots[keys[k].offset] = g_ascii_strtoull(line + strlen(keys[k].key), NULL, 10) * 1024;
                break;
            }
        line = next;
    }
    sys.mem_total = total;
    sys.mem_available = available;
    sys.mem_used = total > available ? total - available : 0;
    sys.mem_buffers = buffers;
    sys.mem_shared = shmem;
    guint64 file_cache = cached + reclaimable + buffers;
    sys.mem_cached = file_cache > shmem ? file_cache - shmem : 0;
    sys.mem_app = anon + shmem;
    sys.mem_kernel = unreclaimable + stack + tables;
    sys.swap_total = swap_total;
    sys.swap_used = swap_total > swap_free ? swap_total - swap_free : 0;

    sys.zram_orig = sys.zram_compr = 0;
    g_autoptr(GDir) blocks = g_dir_open("/sys/block", 0, NULL);
    const char *entry;
    while (blocks && (entry = g_dir_read_name(blocks))) {
        if (!g_str_has_prefix(entry, "zram")) continue;
        g_autofree char *path = g_build_filename("/sys/block", entry, "mm_stat", NULL);
        g_autofree char *mm = read_text(path);
        unsigned long long orig, compr;
        if (mm && sscanf(mm, "%llu %llu", &orig, &compr) == 2) { sys.zram_orig += orig; sys.zram_compr += compr; }
    }

    g_autofree char *psi = read_text("/proc/pressure/memory");
    sys.pressure_some = sys.pressure_full = 0;
    if (psi) {
        char *some = strstr(psi, "some avg10="), *full = strstr(psi, "full avg10=");
        if (some) sys.pressure_some = g_ascii_strtod(some + 11, NULL);
        if (full) sys.pressure_full = g_ascii_strtod(full + 11, NULL);
    }
}

/* ---- Disks ---- */

static gboolean physical_disk(const char *name) {
    if (g_str_has_prefix(name, "loop") || g_str_has_prefix(name, "ram") || g_str_has_prefix(name, "zram") ||
        g_str_has_prefix(name, "dm-") || g_str_has_prefix(name, "md") || g_str_has_prefix(name, "sr"))
        return FALSE;
    g_autofree char *device = g_build_filename("/sys/block", name, "device", NULL);
    return g_file_test(device, G_FILE_TEST_EXISTS);
}

static void read_disks(double seconds) {
    g_autofree char *text = read_text("/proc/diskstats");
    guint64 r = 0, w = 0, rops = 0, wops = 0;
    if (text) {
        char **lines = g_strsplit(text, "\n", -1);
        for (guint i = 0; lines[i]; i++) {
            char name[64];
            unsigned long long reads, sectors_read, writes, sectors_written;
            if (sscanf(lines[i], " %*u %*u %63s %llu %*u %llu %*u %llu %*u %llu", name, &reads, &sectors_read, &writes,
                       &sectors_written) != 5) continue;
            if (!physical_disk(name)) continue;
            r += sectors_read * 512; w += sectors_written * 512; rops += reads; wops += writes;
        }
        g_strfreev(lines);
    }
    if (have_previous && seconds > 0) {
        sys.disk_read_rate = r >= prev_disk_read ? (r - prev_disk_read) / seconds : 0;
        sys.disk_write_rate = w >= prev_disk_write ? (w - prev_disk_write) / seconds : 0;
        sys.disk_read_ops = rops >= prev_disk_read_ops ? (rops - prev_disk_read_ops) / seconds : 0;
        sys.disk_write_ops = wops >= prev_disk_write_ops ? (wops - prev_disk_write_ops) / seconds : 0;
    }
    prev_disk_read = r; prev_disk_write = w; prev_disk_read_ops = rops; prev_disk_write_ops = wops;
    sys.disk_read_total = r; sys.disk_write_total = w; sys.disk_read_ops_total = rops; sys.disk_write_ops_total = wops;

    g_ptr_array_set_size(sys.volumes, 0);
    g_autofree char *mounts = read_text("/proc/self/mounts");
    if (!mounts) return;
    g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    char **lines = g_strsplit(mounts, "\n", -1);
    for (guint i = 0; lines[i]; i++) {
        char device[256], mount[512], fstype[64];
        if (sscanf(lines[i], "%255s %511s %63s", device, mount, fstype) != 3) continue;
        if (!g_str_has_prefix(device, "/dev/") || g_str_has_prefix(device, "/dev/loop")) continue;
        if (g_hash_table_contains(seen, device)) continue;
        if (g_str_has_prefix(mount, "/boot") && !g_str_equal(mount, "/boot")) continue;
        struct statvfs st;
        /* \040 is how /proc/mounts writes a space. */
        g_autofree char *path = g_strcompress(mount);
        if (statvfs(path, &st) != 0 || st.f_blocks == 0) continue;
        g_hash_table_add(seen, g_strdup(device));
        Volume *v = g_new0(Volume, 1);
        v->device = g_strdup(device);
        v->mount = g_steal_pointer(&path);
        v->fstype = g_strdup(fstype);
        v->size = (guint64)st.f_blocks * st.f_frsize;
        v->used = v->size - (guint64)st.f_bfree * st.f_frsize;
        g_ptr_array_add(sys.volumes, v);
    }
    g_strfreev(lines);
}

/* ---- Network ---- */

static void read_network(double seconds) {
    g_autofree char *text = read_text("/proc/net/dev");
    g_ptr_array_set_size(sys.ifaces, 0);
    if (!text) return;
    guint64 rx = 0, tx = 0, rxp = 0, txp = 0, all_rx = 0, all_tx = 0, all_rxp = 0, all_txp = 0;
    gboolean any_physical = FALSE;
    char **lines = g_strsplit(text, "\n", -1);
    for (guint i = 2; lines[i]; i++) {
        char *colon = strchr(lines[i], ':');
        if (!colon) continue;
        *colon = '\0';
        g_autofree char *name = g_strstrip(g_strdup(lines[i]));
        unsigned long long r, rp, t, tp;
        if (sscanf(colon + 1, "%llu %llu %*u %*u %*u %*u %*u %*u %llu %llu", &r, &rp, &t, &tp) != 4) continue;
        if (g_str_equal(name, "lo")) continue;
        g_autofree char *device = g_strdup_printf("/sys/class/net/%s/device", name);
        g_autofree char *wireless = g_strdup_printf("/sys/class/net/%s/wireless", name);
        g_autofree char *operstate = g_strdup_printf("/sys/class/net/%s/operstate", name);
        g_autofree char *state = read_text(operstate);
        gboolean physical = g_file_test(device, G_FILE_TEST_EXISTS);
        Iface *iface = g_new0(Iface, 1);
        iface->name = g_strdup(name);
        iface->rx = r; iface->tx = t; iface->rx_packets = rp; iface->tx_packets = tp;
        iface->wireless = g_file_test(wireless, G_FILE_TEST_EXISTS);
        iface->up = state && g_str_has_prefix(state, "up");
        guint64 *prev = g_hash_table_lookup(prev_iface, name);
        if (prev && seconds > 0) {
            iface->rx_rate = r >= prev[0] ? (r - prev[0]) / seconds : 0;
            iface->tx_rate = t >= prev[1] ? (t - prev[1]) / seconds : 0;
        }
        guint64 *now = g_new(guint64, 2);
        now[0] = r; now[1] = t;
        g_hash_table_insert(prev_iface, g_strdup(name), now);
        /* Only physical links count toward the total, so bridges and containers are not counted twice. */
        if (physical) { any_physical = TRUE; rx += r; tx += t; rxp += rp; txp += tp; }
        all_rx += r; all_tx += t; all_rxp += rp; all_txp += tp;
        /* Container and VM plumbing (bridges, veth pairs) is left out of the list; VPN tunnels stay. */
        gboolean plumbing = g_str_has_prefix(name, "veth") || g_str_has_prefix(name, "docker") ||
                            g_str_has_prefix(name, "br-") || g_str_has_prefix(name, "virbr") ||
                            g_str_has_prefix(name, "vnet");
        if (physical || (iface->up && !plumbing)) g_ptr_array_add(sys.ifaces, iface);
        else iface_free(iface);
    }
    g_strfreev(lines);
    if (!any_physical) { rx = all_rx; tx = all_tx; rxp = all_rxp; txp = all_txp; }
    if (have_previous && seconds > 0) {
        sys.net_rx_rate = rx >= prev_rx ? (rx - prev_rx) / seconds : 0;
        sys.net_tx_rate = tx >= prev_tx ? (tx - prev_tx) / seconds : 0;
        sys.net_rx_packets_rate = rxp >= prev_rx_packets ? (rxp - prev_rx_packets) / seconds : 0;
        sys.net_tx_packets_rate = txp >= prev_tx_packets ? (txp - prev_tx_packets) / seconds : 0;
    }
    prev_rx = rx; prev_tx = tx; prev_rx_packets = rxp; prev_tx_packets = txp;
    sys.net_rx_total = rx; sys.net_tx_total = tx; sys.net_rx_packets = rxp; sys.net_tx_packets = txp;
}

/* ---- Together ---- */

void sample_init(void) {
    ticks_per_second = sysconf(_SC_CLK_TCK);
    processes = g_hash_table_new_full(NULL, NULL, NULL, proc_free);
    users = g_hash_table_new_full(NULL, NULL, NULL, g_free);
    prev_iface = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    sys.cores = (int)sysconf(_SC_NPROCESSORS_CONF);
    if (sys.cores < 1) sys.cores = 1;
    sys.core_load = g_new0(double, sys.cores);
    prev_core_total = g_new0(guint64, sys.cores);
    prev_core_idle = g_new0(guint64, sys.cores);
    sys.volumes = g_ptr_array_new_with_free_func(volume_free);
    sys.ifaces = g_ptr_array_new_with_free_func(iface_free);
    sys.cpu_idle = 100;
    temperature_path = find_temperature();

    g_autofree char *cpuinfo = read_text("/proc/cpuinfo");
    char *model = cpuinfo ? strstr(cpuinfo, "model name") : NULL;
    if (model && (model = strchr(model, ':'))) {
        char *end = strchr(model, '\n');
        g_autofree char *raw = g_strndup(model + 1, end ? (gsize)(end - model - 1) : strlen(model + 1));
        /* "13th Gen Intel(R) Core(TM) i9-13900K" → "13th Gen Intel Core i9-13900K" */
        GString *clean = g_string_new(g_strstrip(raw));
        g_string_replace(clean, "(R)", "", 0);
        g_string_replace(clean, "(TM)", "", 0);
        g_string_replace(clean, "  ", " ", 0);
        sys.cpu_model = g_string_free(clean, FALSE);
    }
    g_autofree char *stat = read_text("/proc/stat");
    char *btime = stat ? strstr(stat, "\nbtime ") : NULL;
    if (btime) boot_time = g_ascii_strtoull(btime + 7, NULL, 10);
    gpu_init();
}

void sample_refresh(gboolean sockets) {
    gint64 now = g_get_monotonic_time();
    double seconds = last_time ? (now - last_time) / 1e6 : 0;
    generation++;
    read_cpu();
    read_memory();
    read_disks(seconds);
    read_network(seconds);
    read_processes(seconds, sockets);
    gpu_refresh(&sys.gpu, processes, last_time ? (guint64)(now - last_time) : 0);
    last_time = now;
    have_previous = TRUE;
}
