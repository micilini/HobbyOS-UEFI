#include "measurement_plan.h"
#include "shell.h"
#include "../core/clock.h"
#include "../core/scheduler.h"
#include "../core/semaphore.h"
#include "../drivers/serial.h"
#include "../graphics/console.h"
#include "../libc/string.h"
#include "../smp/smp_topology.h"

#if !defined(HOBBYOS_SELFTEST) || !defined(HOBBYOS_MEASUREMENT_PLAN) || \
    defined(HOBBYOS_SERIAL_CONSOLE) || defined(HOBBYOS_SELFTEST_AUTORUN) || \
    !HOBBYOS_LOCK_VALIDATOR || !HOBBYOS_CONCURRENCY_MEASURE || HOBBYOS_IRQ_LATENCY
#error Invalid measurement plan configuration
#endif

#define U64(v) ((unsigned long long)(v))

/* No command input. All entries use synchronous registry handlers, including
 * the handlers which wait for their workers and verify quiescence. */
static const char *const operations[] = {
    "irq check", "irq boot", "mem", "cpu topology",
    "clockdiag check", "accounttest clock-smp 24 1000000",
    /* Checking GS also requires a real first dispatch on every AP. */
    "locktest progress 24 2000", "cpulocal check", "alloctest hardening", "alloctest cache",
    "alloctest census", "taskdiag rcu", "lockdiag stats",
    "concurrency wake-churn", "lockdiag stats", "concurrency cpu-batch",
    "lockdiag stats", "concurrency mixed-priority", "lockdiag stats",
    "clockdiag check", "taskdiag rcu", "taskdiag check",
    "irq check", "mem"
};
static semaphore_t ready;

void measurement_plan_init(void) { sem_init(&ready, 0); }
void measurement_plan_release(void)
{
    if (!sem_signal(&ready)) serial_write_all("[MEASURE][RELEASE] FAIL\n");
}

static bool execute(unsigned seq, uint64_t run, task_handle_t owner)
{
    char line[240];
    int n = ksnprintf(line, sizeof(line),
        "\n[MEASURE][OP] run=%llu seq=%u command=%s\n", U64(run), seq, operations[seq-1]);
    if (n <= 0 || (size_t)n >= sizeof(line) || !serial_measurement_begin(line))
        return false;
    uint64_t begin = clock_monotonic_ns();
    int status = shell_execute_command_line_for_selftest(operations[seq-1]);
    uint64_t end = clock_monotonic_ns();
    task_handle_t current;
    bool same = scheduler_current_task_handle(&current) &&
                current.id == owner.id &&
                current.lifecycle_generation == owner.lifecycle_generation;
    n = ksnprintf(line, sizeof(line),
        "\n[MEASURE][END] run=%llu seq=%u rc=%d same=%u begin_ns=%llu end_ns=%llu",
        U64(run), seq, status, (unsigned)same, U64(begin), U64(end));
    return n > 0 && (size_t)n < sizeof(line) && serial_measurement_end(line) &&
           status == 0 && same && end >= begin && begin >= run;
}

void measurement_plan_run(void)
{
    /* Only the shell calls this, after publishing its startup, before its
     * keyboard loop. The permanent release permit also covers late startup. */
    sem_wait(&ready);
    task_handle_t owner;
    const unsigned count = sizeof(operations)/sizeof(operations[0]);
    const uint64_t run = clock_monotonic_ns();
    if (!run || !scheduler_current_task_handle(&owner) || !owner.id ||
        !owner.lifecycle_generation || g_cpu_count != 24) {
        serial_write_all("[MEASURE][PLAN] FAIL reason=population-or-owner\n");
        return;
    }
    char line[224];
    int n = ksnprintf(line, sizeof(line),
        "\n[MEASURE][PLAN] schema=2 run=%llu task=%llu life=%llu cpus=%u operations=%u\n",
        U64(run), U64(owner.id), U64(owner.lifecycle_generation), g_cpu_count, count);
    if (n <= 0 || (size_t)n >= sizeof(line)) return;
    serial_write_all(line);
    unsigned done = 0;
    while (done < count && execute(done + 1, run, owner)) ++done;
    n = ksnprintf(line, sizeof(line),
        "\n[MEASURE][RESULT] %s run=%llu completed=%u\n",
        done == count ? "PASS" : "FAIL", U64(run), done);
    if (n > 0 && (size_t)n < sizeof(line)) serial_write_all(line);
    console_write(done == count ? "\nMeasurement plan complete.\n" :
                                  "\nMeasurement plan stopped. See serial log.\n");
}
