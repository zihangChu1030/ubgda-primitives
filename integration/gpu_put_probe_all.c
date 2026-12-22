/* SPDX-License-Identifier: MIT
 * Integrated UBGDA probe launcher.
 *
 * The nine primitives remain in their individually validated implementation
 * variants (under integration/primitives/<variant>).  Each variant's probe
 * translation unit is compiled with its main() renamed, then linked into
 * this one executable.  The launcher selects the right implementation and
 * matching backend library from GPUP_OP, so the final hardware check uses a
 * single command/binary without rewriting already-validated device paths.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int gpup_probe_put_value_main(int argc, char **argv);
int gpup_probe_get_main(int argc, char **argv);
int gpup_probe_signal_add_main(int argc, char **argv);
int gpup_probe_wait_main(int argc, char **argv);
int gpup_probe_quiet_main(int argc, char **argv);
int gpup_probe_flush_main(int argc, char **argv);
int gpup_probe_wait_signal_main(int argc, char **argv);
int gpup_probe_put_tail_add_main(int argc, char **argv);

struct variant_entry {
    const char *op;
    const char *variant;
    int (*entry)(int, char **);
};

/* "put" uses the put_value variant's baseline put path; flush-modified's
 * probe also supports put/quiet/flush, but mapping each op to one canonical
 * variant keeps backend library selection deterministic. */
static const struct variant_entry kEntries[] = {
    { "put",          "put_value",    gpup_probe_put_value_main },
    { "put_value",    "put_value",    gpup_probe_put_value_main },
    { "get",          "get",          gpup_probe_get_main },
    { "signal_add",   "signal_add",   gpup_probe_signal_add_main },
    { "wait",         "wait",         gpup_probe_wait_main },
    { "quiet",        "quiet",        gpup_probe_quiet_main },
    { "flush",        "flush",        gpup_probe_flush_main },
    { "wait_signal",  "wait_signal",  gpup_probe_wait_signal_main },
    { "put_tail_add", "put_tail_add", gpup_probe_put_tail_add_main },
};

static int exe_dir(char *out, size_t cap)
{
    char path[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", path, sizeof(path) - 1);
    if (n < 0 || (size_t)n >= sizeof(path)) return 1;
    path[n] = '\0';
    char *slash = strrchr(path, '/');
    if (!slash) return 1;
    *slash = '\0';
    if (strlen(path) >= cap) return 1;
    strcpy(out, path);
    return 0;
}

int main(int argc, char **argv)
{
    const char *op = getenv("GPUP_OP");
    if (!op || !*op) op = "put";
    const struct variant_entry *hit = NULL;
    for (size_t i = 0; i < sizeof(kEntries) / sizeof(kEntries[0]); i++) {
        if (!strcmp(op, kEntries[i].op)) { hit = &kEntries[i]; break; }
    }
    if (!hit) {
        fprintf(stderr,
                "GPUP_OP must be one of: put put_value get signal_add wait quiet "
                "flush wait_signal put_tail_add (got '%s')\n", op);
        return 2;
    }
    setenv("GPUP_OP", op, 1);

    char backend[PATH_MAX];
    const char *env_backend = getenv("GPUP_BACKEND");
    if (env_backend && *env_backend) {
        snprintf(backend, sizeof(backend), "%s", env_backend);
    } else {
        char dir[PATH_MAX];
        if (exe_dir(dir, sizeof(dir))) {
            fprintf(stderr, "GPUP_INTEGRATION cannot locate executable directory\n");
            return 2;
        }
        int n = snprintf(backend, sizeof(backend),
                         "%s/build/libgpu_put_backend_%s.so", dir, hit->variant);
        if (n < 0 || (size_t)n >= sizeof(backend)) {
            fprintf(stderr, "GPUP_INTEGRATION backend path too long\n");
            return 2;
        }
        setenv("GPUP_BACKEND", backend, 1);
    }
    fprintf(stderr, "GPUP_INTEGRATION op=%s variant=%s backend=%s\n",
            op, hit->variant, backend);
    return hit->entry(argc, argv);
}
