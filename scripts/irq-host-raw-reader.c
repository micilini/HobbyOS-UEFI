/* Copy raw pages from an already configured, task-owned tracefs instance.
 * The installed libtracefs API supplies the same raw reader used by trace-cmd.
 * This program never configures tracing, affinity, priority or the guest.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <tracefs.h>

struct reader {
    struct tracefs_cpu *cpu;
    int output, index, error;
    size_t bytes;
    pthread_t thread;
};
static volatile sig_atomic_t stopping;
static atomic_size_t total;
static size_t limit;
static atomic_int failed;

static void stop(int signal_number) { (void)signal_number; stopping = 1; }

static void *copy_pages(void *argument)
{
    struct reader *r = argument;
    int size = tracefs_cpu_read_size(r->cpu);
    void *buffer = malloc((size_t)size);
    if (!buffer) { r->error = ENOMEM; atomic_store(&failed, 1); return NULL; }
    for (;;) {
        errno = 0;
        int n = tracefs_cpu_buffered_read(r->cpu, buffer, true);
        if (n <= 0 && stopping && (n == 0 || errno == EAGAIN))
            n = tracefs_cpu_flush(r->cpu, buffer);
        if (n < 0 && errno != EAGAIN && errno != EINTR) {
            r->error = errno ? errno : EIO;
            break;
        }
        if (n <= 0) {
            if (stopping || atomic_load(&failed)) break;
            const struct timespec delay = {0, 1000000};
            nanosleep(&delay, NULL);
            continue;
        }
        if (n != size || atomic_fetch_add(&total, (size_t)n) + (size_t)n > limit) {
            r->error = n != size ? EPROTO : EFBIG;
            break;
        }
        size_t done = 0;
        while (done < (size_t)n) {
            ssize_t written = write(r->output, (char *)buffer + done, (size_t)n - done);
            if (written < 0 && errno == EINTR) continue;
            if (written <= 0) { r->error = errno ? errno : EIO; break; }
            done += (size_t)written;
        }
        r->bytes += done;
        if (r->error) break;
    }
    if (r->error) atomic_store(&failed, 1);
    free(buffer);
    return NULL;
}

int main(int argc, char **argv)
{
    if (argc != 5 || strncmp(argv[1], "observer-binary-", 16) || strchr(argv[1], '/')) return 2;
    char *end;
    limit = strtoull(argv[3], &end, 10);
    if (*end || limit < 4096) return 2;
    unsigned long uid = strtoul(argv[4], &end, 10);
    if (*end || !uid || uid > UINT32_MAX) return 2;
    struct tracefs_instance *instance = tracefs_instance_alloc("/sys/kernel/tracing", argv[1]);
    if (!instance) { perror("instance"); return 2; }
    long count = sysconf(_SC_NPROCESSORS_CONF);
    if (count <= 0 || count > 4096) return 2;
    struct reader *readers = calloc((size_t)count, sizeof(*readers));
    if (!readers) return 2;
    /* All descriptors are opened before dropping privilege and before READY. */
    for (int cpu = 0; cpu < count; ++cpu) {
        char path[4096];
        struct reader *r = &readers[cpu];
        r->index = cpu;
        r->cpu = tracefs_cpu_open(instance, cpu, true);
        if (!r->cpu || tracefs_cpu_read_size(r->cpu) != 4096) return 2;
        if (snprintf(path, sizeof(path), "%s/cpu%d.raw", argv[2], cpu) >= (int)sizeof(path)) return 2;
        r->output = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
        if (r->output < 0) { perror("output"); return 2; }
    }
    if (getuid() == 0 && (setgroups(0, NULL) || setgid((gid_t)uid) || setuid((uid_t)uid))) return 2;
    if (getuid() != uid) return 2;
    signal(SIGTERM, stop);
    signal(SIGINT, stop);
    for (int cpu = 0; cpu < count; ++cpu)
        if (pthread_create(&readers[cpu].thread, NULL, copy_pages, &readers[cpu])) return 2;
    puts("READY"); fflush(stdout);
    for (int cpu = 0; cpu < count; ++cpu) pthread_join(readers[cpu].thread, NULL);
    printf("{\"uid\":%u,\"timing_acceptance\":false,\"cpus\":[", getuid());
    for (int cpu = 0; cpu < count; ++cpu) {
        struct reader *r = &readers[cpu];
        printf("%s{\"cpu\":%d,\"bytes\":%zu,\"error\":%d}", cpu ? "," : "", cpu, r->bytes, r->error);
        close(r->output);
        tracefs_cpu_close(r->cpu);
    }
    puts("]}");
    tracefs_instance_free(instance);
    free(readers);
    return atomic_load(&failed) ? 1 : 0;
}
