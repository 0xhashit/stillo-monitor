/* The System Monitor's readers: /proc/PID/stat with awkward names, command lines, sizes, and one live sample. */
#include "monitor.h"
#include <string.h>
#include <unistd.h>


static void test_stat(void) {
    Proc p = {0};
    const char *text = "1234 (Web Content) (x)) S 1 1234 1234 0 -1 4194560 100 0 0 0 250 50 0 0 20 0 7 0 8888 1000 "
                       "200 18446744073709551615 0 0 0 0 0 0 0 0 0 0 0 0 17 3 0 0 0 0 0";
    g_assert_true(sample_parse_stat(text, &p));
    g_assert_cmpint(p.pid, ==, 1234);
    g_assert_cmpstr(p.comm, ==, "Web Content) (x)");
    g_assert_cmpint(p.state, ==, 'S');
    g_assert_cmpint(p.ppid, ==, 1);
    g_assert_cmpuint(p.cpu_ticks, ==, 300);
    g_assert_cmpint(p.threads, ==, 7);
    g_assert_cmpuint(p.start_ticks, ==, 8888);
    g_assert_false(p.kernel);
    const char *kthread = "2 (kthreadd) S 0 0 0 0 -1 2129984 0 0 0 0 0 0 0 0 20 0 1 0 1 0 0";
    g_assert_true(sample_parse_stat(kthread, &p));
    g_assert_true(p.kernel);
    g_assert_false(sample_parse_stat("garbage", &p));
    g_free(p.comm);
}

static void test_cmdline(void) {
    const char data[] = "/usr/bin/python3\0-m\0http.server\0\0";
    g_autofree char *line = sample_join_cmdline(data, sizeof data - 1);
    g_assert_cmpstr(line, ==, "/usr/bin/python3 -m http.server");
    g_assert_null(sample_join_cmdline("\0", 1));
}

static void test_format(void) {
    g_autofree char *a = format_bytes(512), *b = format_bytes(1536), *c = format_bytes(5ull << 30);
    g_assert_cmpstr(a, ==, "512 bytes");
    g_assert_true(g_str_has_suffix(b, " KB"));
    g_assert_true(g_str_has_suffix(c, " GB"));
    g_autofree char *d = format_duration(3725.5);
    g_assert_true(g_str_has_prefix(d, "1:02:05"));
}

static void test_live(void) {
    sample_init();
    sample_refresh(TRUE);
    g_usleep(200000);
    sample_refresh(TRUE);
    System *s = sample_system();
    g_assert_cmpint(s->cores, >, 0);
    g_assert_cmpuint(s->mem_total, >, 0);
    g_assert_cmpuint(s->mem_used, <=, s->mem_total);
    g_assert_cmpint(s->processes, >, 0);
    Proc *self = g_hash_table_lookup(sample_processes(), GINT_TO_POINTER(getpid()));
    g_assert_nonnull(self);
    g_assert_cmpuint(self->uid, ==, getuid());
    g_assert_true(self->io_known);
    g_assert_cmpuint(self->rss, >, 0);
    g_assert_nonnull(strstr(self->command, "test-monitor-sample"));
}

int main(int argc, char **argv) {
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/monitor/stat", test_stat);
    g_test_add_func("/monitor/cmdline", test_cmdline);
    g_test_add_func("/monitor/format", test_format);
    g_test_add_func("/monitor/live", test_live);
    return g_test_run();
}
