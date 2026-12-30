/* Compile the actual adapter in this translation unit so the fixture can set
 * its private entry journal. Only IF, identity delivery and terminal panic are
 * substituted. No product test hook, GS dereference or scheduler is required. */
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lock_validator.c"

volatile int g_panic_in_progress;
static jmp_buf terminal;
static uint64_t mock_flags;
static unsigned current_cpu, migrations, lookups;
static bool migration_pending, identity_available = true;
static const char *panic_message;

irq_flags_t irq_save(void)
{
    uint64_t saved = mock_flags;
    mock_flags &= ~512ull;
    return saved;
}

void irq_latency_restore(uint64_t saved)
{
    mock_flags = saved;
    if (migration_pending && (saved & 512)) {
        current_cpu = 1;
        ++migrations;
        migration_pending = false;
    }
}

bool cpu_local_emergency_slot(cpu_slot_t *out)
{
    ++lookups;
    *out = current_cpu;
    if (migration_pending && (mock_flags & 512)) {
        /* A tick resumes this task on CPU 1. Another task now on CPU 0
         * enters an exception before the caller reads CPU 0's journal. */
        current_cpu = 1;
        ++migrations;
        migration_pending = false;
        g_lock_context[0].exception_depth = 1;
    }
    return identity_available;
}

void kpanic(const char *message)
{
    panic_message = message;
    longjmp(terminal, 1);
}

void panic_halt_secondary(void)
{
    panic_message = "secondary panic halt";
    longjmp(terminal, 1);
}

static bool invoke(void)
{
    if (setjmp(terminal)) return true;
    lock_validator_context_guard();
    return false;
}

static void require(bool ok, const char *reason)
{
    if (!ok) {
        fprintf(stderr, "REJECT %s\n", reason);
        exit(1);
    }
}

int main(void)
{
    mock_flags = 0x246;
    current_cpu = 0;
    migration_pending = true;
    g_exception_users = 1;
    g_lock_context[2].exception_depth = 1;
    require(!invoke(), "migration_stable_exception_lookup");
    require(mock_flags == 0x246 && current_cpu == 1 && migrations == 1,
            "migration_delivered_after_local_read");

    mock_flags = 0x46;
    current_cpu = 0;
    g_lock_context[0].exception_depth = 0;
    require(!invoke() && mock_flags == 0x46, "masked_entry_flags_preserved");
    g_lock_context[0].exception_depth = 1;
    require(invoke() && !strcmp(panic_message,
            "LOCK: unsupported exception or NMI lock operation"),
            "local_exception_rejected");

    /* Context is independent of IF; a corrupted GS base is never read. */
    mock_flags = 0x246;
    require(invoke(), "enabled_exception_rejected");
    identity_available = false;
    g_lock_context[HOBBYOS_MAX_CPUS].exception_depth = 1;
    require(invoke(), "bootstrap_exception_rejected");

    g_exception_users = 0;
    lookups = 0;
    mock_flags = 0x246;
    require(!invoke() && !lookups && mock_flags == 0x246,
            "empty_exception_fast_path");
    g_panic_in_progress = 1;
    require(invoke() && !lookups && !strcmp(panic_message, "secondary panic halt"),
            "panic_without_identity_access");
    puts("PASS actual adapter context: cases=7 migration=deferred flags=exact emergency=independent");
    return 0;
}
