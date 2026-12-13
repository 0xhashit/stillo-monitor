/* The graphics card. NVIDIA cards are read through NVML, which the driver ships (libnvidia-ml.so.1); it is
 * loaded at run time, so the monitor neither needs it to build nor to start. AMD and Intel cards are read
 * from sysfs (amdgpu reports load and video memory; others give at least their name). */
#include "monitor.h"
#include <dlfcn.h>
#include <string.h>

/* NVML's types, as far as they are used here (nvml.h, API version 2+). */
typedef void *NvDevice;
typedef struct { unsigned int gpu, memory; } NvUtilization;
typedef struct { unsigned long long total, free, used; } NvMemory;
typedef struct { unsigned int pid; unsigned long long used_memory; unsigned int gpu_instance, compute_instance; } NvProcess;
typedef struct { unsigned int pid; unsigned long long timestamp; unsigned int sm, mem, enc, dec; } NvProcessSample;
enum { NV_SUCCESS = 0, NV_INSUFFICIENT_SIZE = 7 };

static struct {
    gboolean ready;
    NvDevice device;
    int (*get_name)(NvDevice, char *, unsigned int);
    int (*get_utilization)(NvDevice, NvUtilization *);
    int (*get_memory)(NvDevice, NvMemory *);
    int (*get_temperature)(NvDevice, int, unsigned int *);
    int (*get_power)(NvDevice, unsigned int *);
    int (*get_power_limit)(NvDevice, unsigned int *);
    int (*get_clock)(NvDevice, int, unsigned int *);
    int (*get_fan)(NvDevice, unsigned int *);
    int (*get_encoder)(NvDevice, unsigned int *, unsigned int *);
    int (*get_decoder)(NvDevice, unsigned int *, unsigned int *);
    int (*graphics_processes)(NvDevice, unsigned int *, NvProcess *);
    int (*compute_processes)(NvDevice, unsigned int *, NvProcess *);
    int (*process_utilization)(NvDevice, NvProcessSample *, unsigned int *, unsigned long long);
} nv;

static char *sysfs_card; /* /sys/class/drm/cardN/device for a card NVML does not cover */

static gboolean nvml_load(Gpu *gpu) {
    void *lib = dlopen("libnvidia-ml.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib) return FALSE;
    int (*init)(void) = dlsym(lib, "nvmlInit_v2");
    int (*count)(unsigned int *) = dlsym(lib, "nvmlDeviceGetCount_v2");
    int (*handle)(unsigned int, NvDevice *) = dlsym(lib, "nvmlDeviceGetHandleByIndex_v2");
    int (*driver)(char *, unsigned int) = dlsym(lib, "nvmlSystemGetDriverVersion");
    unsigned int n = 0;
    if (!init || !count || !handle || init() != NV_SUCCESS || count(&n) != NV_SUCCESS || n == 0 ||
        handle(0, &nv.device) != NV_SUCCESS) {
        dlclose(lib);
        return FALSE;
    }
    nv.get_name = dlsym(lib, "nvmlDeviceGetName");
    nv.get_utilization = dlsym(lib, "nvmlDeviceGetUtilizationRates");
    nv.get_memory = dlsym(lib, "nvmlDeviceGetMemoryInfo");
    nv.get_temperature = dlsym(lib, "nvmlDeviceGetTemperature");
    nv.get_power = dlsym(lib, "nvmlDeviceGetPowerUsage");
    nv.get_power_limit = dlsym(lib, "nvmlDeviceGetEnforcedPowerLimit");
    nv.get_clock = dlsym(lib, "nvmlDeviceGetClockInfo");
    nv.get_fan = dlsym(lib, "nvmlDeviceGetFanSpeed");
    nv.get_encoder = dlsym(lib, "nvmlDeviceGetEncoderUtilization");
    nv.get_decoder = dlsym(lib, "nvmlDeviceGetDecoderUtilization");
    nv.graphics_processes = dlsym(lib, "nvmlDeviceGetGraphicsRunningProcesses_v3");
    nv.compute_processes = dlsym(lib, "nvmlDeviceGetComputeRunningProcesses_v3");
    nv.process_utilization = dlsym(lib, "nvmlDeviceGetProcessUtilization");
    char name[96] = "", version[80] = "";
    if (nv.get_name) nv.get_name(nv.device, name, sizeof name);
    if (driver) driver(version, sizeof version);
    gpu->name = g_strdup(name[0] ? name : "NVIDIA graphics");
    gpu->driver = version[0] ? g_strdup_printf("NVIDIA %s", version) : g_strdup("NVIDIA");
    nv.ready = TRUE;
    return TRUE;
}

static char *read_line(const char *dir, const char *file) {
    g_autofree char *path = g_build_filename(dir, file, NULL);
    char *text = NULL;
    if (!g_file_get_contents(path, &text, NULL, NULL)) return NULL;
    return g_strstrip(text);
}

static void sysfs_find(Gpu *gpu) {
    g_autoptr(GDir) dir = g_dir_open("/sys/class/drm", 0, NULL);
    const char *entry;
    while (dir && (entry = g_dir_read_name(dir))) {
        if (!g_str_has_prefix(entry, "card") || strchr(entry, '-')) continue;
        g_autofree char *device = g_build_filename("/sys/class/drm", entry, "device", NULL);
        g_autofree char *vendor = read_line(device, "vendor");
        if (!vendor) continue;
        g_autofree char *driver_link = g_build_filename(device, "driver", NULL);
        g_autofree char *target = g_file_read_link(driver_link, NULL);
        g_autofree char *driver = target ? g_path_get_basename(target) : g_strdup("");
        const char *brand = g_str_equal(vendor, "0x1002") ? "AMD Radeon graphics"
                          : g_str_equal(vendor, "0x8086") ? "Intel graphics"
                          : g_str_equal(vendor, "0x10de") ? "NVIDIA graphics" : NULL;
        if (!brand) continue;
        /* Prefer a card that reports its load (a discrete amdgpu) over an integrated one that does not. */
        g_autofree char *busy = g_build_filename(device, "gpu_busy_percent", NULL);
        gboolean reports = g_file_test(busy, G_FILE_TEST_EXISTS);
        if (sysfs_card && !reports) continue;
        g_free(sysfs_card);
        sysfs_card = g_steal_pointer(&device);
        g_free(gpu->name); g_free(gpu->driver);
        gpu->name = g_strdup(brand);
        gpu->driver = g_strdup(driver);
        gpu->present = TRUE;
        if (reports) break;
    }
}

void gpu_init(void) {
    Gpu *gpu = &sample_system()->gpu;
    gpu->temperature = gpu->power = gpu->power_limit = -1;
    gpu->fan = gpu->encoder = gpu->decoder = gpu->clock_mhz = gpu->mem_clock_mhz = -1;
    if (nvml_load(gpu)) gpu->present = TRUE;
    else sysfs_find(gpu);
}

static void nvml_processes(GHashTable *processes, guint64 interval_us) {
    GHashTableIter iter;
    gpointer value;
    g_hash_table_iter_init(&iter, processes);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        Proc *p = value;
        p->gpu_known = TRUE;
        p->gpu = 0;
        p->gpu_mem = 0;
    }
    int (*lists[])(NvDevice, unsigned int *, NvProcess *) = {nv.graphics_processes, nv.compute_processes};
    g_autoptr(GHashTable) counted = g_hash_table_new(NULL, NULL);
    for (guint l = 0; l < G_N_ELEMENTS(lists); l++) {
        if (!lists[l]) continue;
        unsigned int count = 64;
        g_autofree NvProcess *list = g_new0(NvProcess, count);
        int status = lists[l](nv.device, &count, list);
        if (status == NV_INSUFFICIENT_SIZE) {
            count += 16;
            g_free(list);
            list = g_new0(NvProcess, count);
            status = lists[l](nv.device, &count, list);
        }
        if (status != NV_SUCCESS) continue;
        for (unsigned int i = 0; i < count; i++) {
            Proc *p = g_hash_table_lookup(processes, GINT_TO_POINTER((int)list[i].pid));
            /* A process in both lists (graphics and compute) is counted once. */
            if (!p || g_hash_table_contains(counted, GINT_TO_POINTER((int)list[i].pid))) continue;
            g_hash_table_add(counted, GINT_TO_POINTER((int)list[i].pid));
            if (list[i].used_memory != G_MAXUINT64) p->gpu_mem = list[i].used_memory;
        }
    }
    if (!nv.process_utilization) return;
    unsigned int count = 256;
    g_autofree NvProcessSample *samples = g_new0(NvProcessSample, count);
    /* Samples newer than the last interval (NVML stamps them in microseconds of wall time). */
    unsigned long long since = (unsigned long long)(g_get_real_time() - (gint64)MAX(interval_us, 1000000));
    if (nv.process_utilization(nv.device, samples, &count, since) != NV_SUCCESS) return;
    for (unsigned int i = 0; i < count; i++) {
        Proc *p = g_hash_table_lookup(processes, GINT_TO_POINTER((int)samples[i].pid));
        if (p) p->gpu = MAX(p->gpu, (double)MIN(samples[i].sm, 100u));
    }
}

void gpu_refresh(Gpu *gpu, GHashTable *processes, guint64 interval_us) {
    if (nv.ready) {
        NvUtilization u;
        if (nv.get_utilization && nv.get_utilization(nv.device, &u) == NV_SUCCESS) {
            gpu->util = u.gpu;
            gpu->mem_util = u.memory;
        }
        NvMemory m;
        if (nv.get_memory && nv.get_memory(nv.device, &m) == NV_SUCCESS) {
            gpu->vram_total = m.total;
            gpu->vram_used = m.used;
        }
        unsigned int v, period;
        gpu->temperature = nv.get_temperature && nv.get_temperature(nv.device, 0, &v) == NV_SUCCESS ? (double)v : -1;
        gpu->power = nv.get_power && nv.get_power(nv.device, &v) == NV_SUCCESS ? v / 1000.0 : -1;
        gpu->power_limit = nv.get_power_limit && nv.get_power_limit(nv.device, &v) == NV_SUCCESS ? v / 1000.0 : -1;
        gpu->clock_mhz = nv.get_clock && nv.get_clock(nv.device, 0, &v) == NV_SUCCESS ? (int)v : -1;
        gpu->mem_clock_mhz = nv.get_clock && nv.get_clock(nv.device, 2, &v) == NV_SUCCESS ? (int)v : -1;
        gpu->fan = nv.get_fan && nv.get_fan(nv.device, &v) == NV_SUCCESS ? (int)v : -1;
        gpu->encoder = nv.get_encoder && nv.get_encoder(nv.device, &v, &period) == NV_SUCCESS ? (int)v : -1;
        gpu->decoder = nv.get_decoder && nv.get_decoder(nv.device, &v, &period) == NV_SUCCESS ? (int)v : -1;
        nvml_processes(processes, interval_us);
        return;
    }
    if (!sysfs_card) return;
    g_autofree char *busy = read_line(sysfs_card, "gpu_busy_percent");
    g_autofree char *used = read_line(sysfs_card, "mem_info_vram_used");
    g_autofree char *total = read_line(sysfs_card, "mem_info_vram_total");
    g_autofree char *mclk = read_line(sysfs_card, "mem_busy_percent");
    gpu->util = busy ? g_ascii_strtod(busy, NULL) : 0;
    gpu->mem_util = mclk ? g_ascii_strtod(mclk, NULL) : 0;
    gpu->vram_used = used ? g_ascii_strtoull(used, NULL, 10) : 0;
    gpu->vram_total = total ? g_ascii_strtoull(total, NULL, 10) : 0;
    gpu->temperature = -1;
    g_autofree char *hwmon = g_build_filename(sysfs_card, "hwmon", NULL);
    g_autoptr(GDir) dir = g_dir_open(hwmon, 0, NULL);
    const char *entry = dir ? g_dir_read_name(dir) : NULL;
    if (entry) {
        g_autofree char *mon = g_build_filename(hwmon, entry, NULL);
        g_autofree char *temp = read_line(mon, "temp1_input");
        g_autofree char *power = read_line(mon, "power1_average");
        if (!power) power = read_line(mon, "power1_input");
        g_autofree char *cap = read_line(mon, "power1_cap");
        g_autofree char *fan = read_line(mon, "pwm1");
        if (temp) gpu->temperature = g_ascii_strtod(temp, NULL) / 1000.0;
        gpu->power = power ? g_ascii_strtod(power, NULL) / 1e6 : -1;
        gpu->power_limit = cap ? g_ascii_strtod(cap, NULL) / 1e6 : -1;
        gpu->fan = fan ? (int)(g_ascii_strtod(fan, NULL) * 100 / 255) : -1;
    }
    (void)processes;
}
