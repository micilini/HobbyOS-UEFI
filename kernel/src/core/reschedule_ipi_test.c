#include "reschedule_ipi_test.h"
#include "remote_wake_test.h"
#include "clock.h"
#include "dpc.h"
#include "../drivers/usb/xhci/usb_hotplug.h"
#include "interrupt_context.h"
#include "interrupts.h"
#include "interrupt_vectors.h"
#include "panic.h"
#include "preempt.h"
#include "scheduler.h"
#include "../apic/lapic.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../libc/string.h"
#include "../smp/cpu_local.h"

enum { IDLE_UNARMED, SUBJECT_PARKING, IDLE_HELD, PRODUCER_FINISHED };
enum { RESCHEDULE_IRR = 0x200u + 16u * (INT_VECTOR_RESCHEDULE / 32u) };
enum { TIMER_IRR = 0x200u + 16u * (INT_VECTOR_LAPIC_TIMER / 32u), MAX_TIMER_DRAINS = 8 };

static struct {
    uint32_t busy, active, producer_ready, phase, cancel, error, subject_done, producer_done;
    cpu_slot_t target, source;
    uint32_t target_apic, source_apic, pending_irr, gate;
    uint32_t timer_armed, rescue_sent, drains, masks, restores;
    uint32_t original_lvt, held_lvt, restored_lvt, initial_count, divide;
    uint64_t startup_deadline, hold_deadline, generation;
    task_handle_t subject, producer;
    reschedule_publication_t publication;
    remote_wake_receipt_t receipt;
    scheduler_preempt_event_t dispatch;
    scheduler_local_accounting_sample_t before, resumed;
    uint64_t ticks_before, ticks_after, vector_before, vector_after, returned_after;
    scheduler_wake_status_t winner;
    task_wait_result_t result;
} probe;

/* One fresh command per boot. All observations are by value. Each worker
 * writes its own row before joining the release chain on the census. */
static struct {
    task_handle_t normal, peers[HOBBYOS_MAX_CPUS];
    scheduler_preempt_sample_t rows[HOBBYOS_MAX_CPUS];
    uint32_t classes[HOBBYOS_MAX_CPUS];
    uint32_t enabled, pinned, armed, last, source;
    uint64_t census, settled_before, settled_after;
} class_test;

static struct {
    uint32_t enabled, source, armed;
    uint64_t residents, loaded, done;
    task_handle_t peers[HOBBYOS_MAX_CPUS];
    scheduler_preempt_sample_t rows[HOBBYOS_MAX_CPUS];
    uint64_t work[HOBBYOS_MAX_CPUS], sums[HOBBYOS_MAX_CPUS];
    uint64_t ready_generation;
} pull;

static void fail(uint32_t code)
{
    uint32_t expected = 0;
    (void)__atomic_compare_exchange_n(&probe.error, &expected, code, false,
                                      __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

/* Input completion and the periodic poll both post work to an INTERACTIVE
 * consumer. Synchronize before preparing a direct-dispatch measurement.
 * Never block that consumer, mask its producer or change class admission. */
static struct {
    task_handle_t worker;
    uint32_t observed;
    uint64_t before, after, wait;
} background;

static void observe_worker(void *unused)
{
    (void)unused;
    if (!scheduler_current_task_handle(&background.worker)) fail(32);
    else __atomic_store_n(&background.observed,1,__ATOMIC_RELEASE);
}

static bool worker_parked(const task_snapshot_t *row)
{
    return row->state==TASK_BLOCKED && !row->on_cpu && row->wait_active &&
           row->task_class==TASK_CLASS_INTERACTIVE && row->wait_generation &&
           row->wait_kind==TASK_WAIT_SEMAPHORE && row->queue_membership==TASK_QUEUE_WAIT &&
           row->wake_reason==TASK_WAKE_NONE && row->wake_intent.stage==TASK_WAKE_INTENT_NONE;
}

static bool poll_completed(const usb_hotplug_readiness_snapshot_t *progress)
{
    return progress->initialized && !progress->failed && !progress->active_enumerations &&
           progress->poll_completions>background.before;
}

static bool prepare_background(void)
{
    usb_hotplug_readiness_snapshot_t progress;
    if (!irq_is_enabled() || preempt_count() ||
        !usb_hotplug_readiness_snapshot(&progress)) return false;
    background.before=progress.poll_completions;
    do {
        if (progress.failed || clock_monotonic_ns()>=probe.startup_deadline) return false;
        timer_sleep(1);
        if (!usb_hotplug_readiness_snapshot(&progress)) return false;
    } while (!poll_completed(&progress));
    background.after=progress.poll_completions;
    if (dpc_enqueue(observe_worker,NULL)!=0) return false;
    while (!__atomic_load_n(&probe.error,__ATOMIC_ACQUIRE) &&
           clock_monotonic_ns()<probe.startup_deadline) {
        task_snapshot_t row;
        if (__atomic_load_n(&background.observed,__ATOMIC_ACQUIRE) &&
            scheduler_snapshot_task_by_handle(background.worker,&row) && worker_parked(&row)) {
            background.wait=row.wait_generation;
            char line[224];
            int n=ksnprintf(line,sizeof(line),
                "[RESCHEDULE][PREPARE] before=%llu after=%llu worker=%llu life=%llu wait=%llu parked=1\n",
                (unsigned long long)background.before,(unsigned long long)background.after,
                (unsigned long long)background.worker.id,
                (unsigned long long)background.worker.lifecycle_generation,
                (unsigned long long)background.wait);
            if (n<=0 || (size_t)n>=sizeof(line)) return false;
            serial_write_all(line);
            return true;
        }
        timer_sleep(1);
    }
    return false;
}

static bool read_gate(void)
{
    extern void irq_vector_209(void);
    IdtPtr descriptor;
    __asm__ volatile("sidt %0" : "=m"(descriptor));
    if (descriptor.limit < (INT_VECTOR_RESCHEDULE + 1) * sizeof(IdtEntry) - 1)
        return false;
    const IdtEntry *entry = (const IdtEntry *)(uintptr_t)descriptor.base + INT_VECTOR_RESCHEDULE;
    uintptr_t address = ((uint64_t)entry->offset_high << 32) |
                        ((uint64_t)entry->offset_mid << 16) | entry->offset_low;
    return address == (uintptr_t)irq_vector_209 && entry->selector == 8 &&
           entry->type_attributes == IDT_TA_INTERRUPT_GATE && !entry->ist && !entry->reserved;
}

/* Only the bound AP with IF clear may change its timer LVT. The divider
 * and initial count stay programmed throughout the observation. */
static void restore_timer(void)
{
    if (!__atomic_load_n(&probe.timer_armed, __ATOMIC_ACQUIRE)) return;
    if (irq_is_enabled() || cpu_local_slot_raw() != probe.target ||
        probe.target == smp_bsp_cpu_slot())
        kpanic("SELFTEST: invalid reschedule timer restore owner");
    lapic_write(LAPIC_LVT_TIMER, probe.original_lvt);
    probe.restored_lvt = lapic_read(LAPIC_LVT_TIMER);
    if (probe.restored_lvt != probe.original_lvt ||
        lapic_read(LAPIC_TICR) != probe.initial_count ||
        lapic_read(LAPIC_TDCR) != probe.divide)
        kpanic("SELFTEST: reschedule timer restore readback failed");
    ++probe.restores;
    __atomic_store_n(&probe.timer_armed, 0, __ATOMIC_RELEASE);
}

static bool prepare_timer(void)
{
    if (irq_is_enabled() || preempt_count() || cpu_local_slot_raw() != probe.target ||
        probe.target == smp_bsp_cpu_slot() || probe.timer_armed) {
        fail(10);
        return false;
    }
    probe.original_lvt = lapic_read(LAPIC_LVT_TIMER);
    probe.initial_count = lapic_read(LAPIC_TICR);
    probe.divide = lapic_read(LAPIC_TDCR);
    if (probe.original_lvt != (APIC_TIMER_PERIODIC | INT_VECTOR_LAPIC_TIMER) ||
        !probe.initial_count) {
        fail(11);
        return false;
    }
    lapic_write(LAPIC_LVT_TIMER, probe.original_lvt | APIC_TIMER_MASKED);
    probe.held_lvt = lapic_read(LAPIC_LVT_TIMER);
    ++probe.masks;
    __atomic_store_n(&probe.timer_armed, 1, __ATOMIC_RELEASE);
    if (probe.held_lvt != (probe.original_lvt | APIC_TIMER_MASKED)) {
        fail(12);
        restore_timer();
        return false;
    }
    if (lapic_read(TIMER_IRR) & (1u << (INT_VECTOR_LAPIC_TIMER % 32u))) {
        /* Drain an already accepted timer in the normal idle return before
         * admitting a wake or taking the tick baseline. */
        if (++probe.drains > MAX_TIMER_DRAINS) fail(13);
        restore_timer();
        return false;
    }
    return true;
}

void scheduler_ipi_test_rescue_irq(void)
{
    if (__atomic_load_n(&probe.cancel, __ATOMIC_ACQUIRE) &&
        cpu_local_slot_raw() == probe.target)
        restore_timer();
}

static bool idle_hold_admitted(void)
{
    return __atomic_load_n(&probe.active, __ATOMIC_ACQUIRE) &&
           __atomic_load_n(&probe.producer_ready, __ATOMIC_ACQUIRE) &&
           cpu_local_slot_raw() == probe.target &&
           __atomic_load_n(&probe.phase, __ATOMIC_ACQUIRE) == SUBJECT_PARKING;
}

static bool begin_timer_hold(void)
{
    if (__atomic_load_n(&probe.error, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&probe.cancel, __ATOMIC_ACQUIRE) ||
        clock_monotonic_ns() >= probe.startup_deadline)
        return false;
    probe.target_apic = lapic_get_id();
    if (!prepare_timer()) return false;
    uint64_t unused;
    if (irq_is_enabled() || preempt_count() || probe.target == smp_bsp_cpu_slot() ||
        !scheduler_local_accounting_sample(&probe.before) ||
        !interrupt_context_vector_snapshot(probe.target, INT_VECTOR_RESCHEDULE,
                                           &probe.vector_before, &unused) ||
        !interrupt_context_vector_snapshot(probe.target, INT_VECTOR_LAPIC_TIMER,
                                           &probe.ticks_before, &unused)) {
        fail(1);
        restore_timer();
        return false;
    }
    probe.gate = read_gate();
    if (class_test.enabled) class_test.settled_before=scheduler_class_test_settled();
    probe.hold_deadline = clock_monotonic_ns() + UINT64_C(3000000000);
    __atomic_store_n(&probe.phase, IDLE_HELD, __ATOMIC_RELEASE);
    return true;
}

static void hold_for_delivery(void)
{
    if (!begin_timer_hold()) return;
    for (unsigned i = 0; i < 10000000u; ++i) {
        if (__atomic_load_n(&probe.phase, __ATOMIC_ACQUIRE) == PRODUCER_FINISHED) {
            if (__atomic_load_n(&probe.error, __ATOMIC_ACQUIRE)) break;
            if (lapic_read(RESCHEDULE_IRR) & (1u << (INT_VECTOR_RESCHEDULE % 32u))) {
                probe.pending_irr = 1;
                return;
            }
        }
        if (__atomic_load_n(&probe.cancel, __ATOMIC_ACQUIRE) ||
            clock_monotonic_ns() >= probe.hold_deadline) break;
        spin_cpu_relax();
    }
    fail(2);
    restore_timer();
}

/* Only the real idle branch calls here after its IF-clear final pending test. */
void scheduler_ipi_test_idle(void)
{
    if (idle_hold_admitted() && !pull.enabled) hold_for_delivery();
}

static void subject(void *unused)
{
    (void)unused;
    scheduler_wait_admission_t admission;
    if (!scheduler_wait_admit(&admission, 0)) {
        fail(3);
    } else {
        irq_flags_t flags = irq_save();
        task_block_token_t token;
        if (class_test.enabled) class_test.last=cpu_local_slot_raw();
        if (pull.enabled) pull.source=cpu_local_slot_raw();
        if ((!pull.enabled && !class_test.enabled && cpu_local_slot_raw() != probe.target) ||
            !scheduler_prepare_block(NULL, TASK_BLOCKED, TASK_WAIT_GENERIC, 0, &token, &admission)) {
            fail(4);
        } else {
            __atomic_store_n(&probe.generation, token.wait_generation, __ATOMIC_RELEASE);
            __atomic_store_n(&probe.phase, SUBJECT_PARKING, __ATOMIC_RELEASE);
            if (__atomic_load_n(&probe.cancel, __ATOMIC_ACQUIRE)) {
                scheduler_abort_block(&token, TASK_WAKE_CANCELLED);
            } else {
                probe.result = scheduler_commit_block(&token);
                if (class_test.enabled) class_test.settled_after=scheduler_class_test_settled();
                uint64_t unused_count;
                if ((!pull.enabled && !scheduler_remote_test_current(&probe.receipt)) ||
                    !scheduler_local_accounting_sample(&probe.resumed) ||
                    !interrupt_context_vector_snapshot(probe.target, INT_VECTOR_LAPIC_TIMER,
                                                       &probe.ticks_after, &unused_count) ||
                    !interrupt_context_vector_snapshot(probe.target, INT_VECTOR_RESCHEDULE,
                                                       &probe.vector_after, &probe.returned_after))
                    fail(5);
                if (pull.enabled && cpu_local_slot_raw()!=probe.target) fail(40);
                else restore_timer();
            }
        }
        irq_restore(flags);
    }
    __atomic_store_n(&probe.subject_done, 1, __ATOMIC_RELEASE);
}

static void cancel_subject(void)
{
    __atomic_store_n(&probe.cancel, 1, __ATOMIC_RELEASE);
    uint64_t generation = __atomic_load_n(&probe.generation, __ATOMIC_ACQUIRE);
    if (generation)
        (void)scheduler_wake_task_by_identity(probe.subject.id,
            probe.subject.lifecycle_generation, generation, TASK_WAKE_CANCELLED);
    if (__atomic_load_n(&probe.timer_armed, __ATOMIC_ACQUIRE) &&
        !__atomic_exchange_n(&probe.rescue_sent, 1, __ATOMIC_ACQ_REL)) {
        /* A failed test may have left the AP halted or running another task.
         * The marked rescue only restores the original local timer. */
        if (lapic_send_ipi(probe.target_apic, INT_VECTOR_RESCHEDULE) != LAPIC_DELIVERY_SUBMITTED)
            kpanic("SELFTEST: reschedule timer rescue submission failed");
    }
}

static void publish_and_observe(void)
{
    if (__atomic_load_n(&probe.phase, __ATOMIC_ACQUIRE) != IDLE_HELD) {
        fail(6);
    } else {
        scheduler_queue_snapshot_t queue;
        bool watched = class_test.enabled ? scheduler_preempt_watch(class_test.normal) :
            (scheduler_queue_snapshot(probe.target, &queue) && queue.current.id == queue.idle.id &&
             scheduler_preempt_watch(queue.idle));
        irq_flags_t flags = irq_save();
        probe.source_apic = lapic_get_id();
        probe.source = cpu_local_slot_raw();
        probe.winner = scheduler_wake_task_by_identity(probe.subject.id,
            probe.subject.lifecycle_generation, probe.generation, TASK_WAKE_SIGNAL);
        irq_restore(flags);
        if (!watched || probe.winner != SCHED_WAKE_WON ||
            !scheduler_ipi_test_publication(probe.target, &probe.publication))
            fail(7);
        __atomic_store_n(&probe.phase, PRODUCER_FINISHED, __ATOMIC_RELEASE);
        for (unsigned i=0; i<10000000u && !__atomic_load_n(&probe.subject_done, __ATOMIC_ACQUIRE) &&
             !__atomic_load_n(&probe.error, __ATOMIC_ACQUIRE) &&
             clock_monotonic_ns() < probe.hold_deadline; ++i) spin_cpu_relax();
        bool dispatched=__atomic_load_n(&probe.subject_done, __ATOMIC_ACQUIRE);
        if (!dispatched) fail(14);
        if (watched && !scheduler_preempt_watch_result(&probe.dispatch, true)) fail(8);
    }
}

static void producer(void *unused)
{
    (void)unused;
    while ((!__atomic_load_n(&probe.active, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&probe.phase, __ATOMIC_ACQUIRE) != SUBJECT_PARKING) &&
           clock_monotonic_ns() < probe.startup_deadline &&
           !__atomic_load_n(&probe.cancel, __ATOMIC_ACQUIRE) &&
           !__atomic_load_n(&probe.error, __ATOMIC_ACQUIRE)) timer_sleep(1);
    preempt_disable();
    if (!irq_is_enabled() || preempt_count() != 1 || cpu_local_slot_raw() != smp_bsp_cpu_slot() ||
        !__atomic_load_n(&probe.active, __ATOMIC_ACQUIRE) || !probe.subject.id || !probe.producer.id ||
        __atomic_load_n(&probe.phase, __ATOMIC_ACQUIRE) != SUBJECT_PARKING) {
        fail(16);
    } else {
        /* Both mappings have completed. The resident sender services maintenance
         * IRQs while the target crosses its final idle test. */
        __atomic_store_n(&probe.producer_ready, 1, __ATOMIC_RELEASE);
        for (unsigned i=0; i<10000000u &&
             __atomic_load_n(&probe.phase, __ATOMIC_ACQUIRE) != IDLE_HELD &&
             !__atomic_load_n(&probe.cancel, __ATOMIC_ACQUIRE) &&
             !__atomic_load_n(&probe.error, __ATOMIC_ACQUIRE) &&
             clock_monotonic_ns() < probe.startup_deadline; ++i) spin_cpu_relax();
    }
    publish_and_observe();
    preempt_enable();
    if (__atomic_load_n(&probe.error, __ATOMIC_ACQUIRE)) cancel_subject();
    __atomic_store_n(&probe.producer_done, 1, __ATOMIC_RELEASE);
}

static bool terminal(task_handle_t handle, uint64_t deadline)
{
    if (!handle.id) return true;
    task_snapshot_t row;
    do {
        if (!scheduler_snapshot_task_by_handle(handle, &row) ||
            (row.state == TASK_ZOMBIE && !row.on_cpu && row.cleanup_done &&
             row.lifecycle_notify_completed)) return true;
        timer_sleep(1);
    } while (clock_monotonic_ns() < deadline);
    return false;
}

static bool create_fixture_workers(cpu_slot_t bsp)
{
    task_create_options_t options = {.name="ipi-subject", .task_class=TASK_CLASS_NORMAL,
        .flags=TASK_FLAG_SYSTEM, .test_cpu_plus_one=probe.target + 1};
    if (!thread_create_ex_handle(subject, NULL, &options, &probe.subject))
        return false;
    options.name = "ipi-producer";
    options.test_cpu_plus_one = bsp + 1;
    if (!thread_create_ex_handle(producer, NULL, &options, &probe.producer))
        return false;
    __atomic_store_n(&probe.active, 1, __ATOMIC_RELEASE);
    return true;
}

static int report_delivery(bool ended, uint64_t cleanup, cpu_slot_t source)
{
    if (__atomic_load_n(&probe.timer_armed, __ATOMIC_ACQUIRE)) {
        fail(15);
        cancel_subject();
        while (__atomic_load_n(&probe.timer_armed, __ATOMIC_ACQUIRE) &&
               clock_monotonic_ns() < cleanup) timer_sleep(1);
        if (__atomic_load_n(&probe.timer_armed, __ATOMIC_ACQUIRE))
            kpanic("SELFTEST: reschedule timer rescue deadline expired");
    }
    __atomic_store_n(&probe.active, 0, __ATOMIC_RELEASE);
    if (!ended || !__atomic_load_n(&probe.subject_done, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&probe.producer_done, __ATOMIC_ACQUIRE)) {
        char incomplete[224];
        int length=ksnprintf(incomplete,sizeof(incomplete),
            "[RESCHEDULE][INCOMPLETE] error=%u phase=%u subject=%llu producer=%llu resident=%u subject_done=%u producer_done=%u restored=%u\n",
            probe.error,probe.phase,(unsigned long long)probe.subject.id,
            (unsigned long long)probe.producer.id,probe.producer_ready,probe.subject_done,
            probe.producer_done,probe.restores);
        if (length>0 && (size_t)length<sizeof(incomplete)) serial_write_all(incomplete);
        return 1;
    }
    reschedule_publication_t *p = &probe.publication;
    scheduler_preempt_event_t *d = &probe.dispatch;
    bool ok = !probe.error && probe.gate && probe.pending_irr && probe.producer_ready &&
        probe.producer.id && probe.producer.lifecycle_generation &&
        probe.producer.id != probe.subject.id && !probe.rescue_sent &&
        probe.masks == probe.drains + 1 && probe.restores == probe.masks &&
        probe.held_lvt == (probe.original_lvt | APIC_TIMER_MASKED) &&
        probe.restored_lvt == probe.original_lvt &&
        probe.result == TASK_WAIT_RESULT_OK && probe.source == source &&
        probe.source_apic != probe.target_apic && p->source == probe.source &&
        p->task.id == probe.subject.id && p->task.lifecycle_generation == probe.subject.lifecycle_generation &&
        p->wait_generation == probe.generation && p->wake_sequence && p->notice.sequence &&
        p->cell_generation && probe.receipt.generation == p->cell_generation &&
        probe.receipt.ready && probe.receipt.slot == probe.target &&
        probe.receipt.received == probe.vector_after && probe.receipt.decision >= p->notice.sequence &&
        p->notice.action == RESCHEDULE_SEND && p->notice.destination == probe.target &&
        p->notice.apic == probe.target_apic && probe.before.task.id == d->task &&
        probe.before.task.lifecycle_generation == d->lifecycle && d->reason == 4 &&
        d->slot == probe.target && d->apic == probe.target_apic && d->sequence &&
        d->next_task == probe.subject.id && d->next_lifecycle == probe.subject.lifecycle_generation &&
        d->state_locks == 2 && d->lock_set_verified && probe.resumed.slot == probe.target &&
        probe.resumed.task.id == probe.subject.id &&
        probe.resumed.task.lifecycle_generation == probe.subject.lifecycle_generation &&
        probe.vector_after == probe.vector_before + 1 && probe.returned_after == probe.vector_after &&
        probe.ticks_before == probe.ticks_after && probe.before.received == probe.resumed.received &&
        probe.before.accounting_ticks == probe.resumed.accounting_ticks;
    char line[976];
    int size = ksnprintf(line, sizeof(line),
        "[RESCHEDULE][RESULT] schema=4 task=%llu life=%llu wait=%llu wake=%llu request=%llu source=%u source_apic=%u destination=%u apic=%u x2=%u vector=%u idt=%u irr=%u entered_before=%llu entered_after=%llu returned=%llu timer_before=%llu timer_after=%llu accounting_before=%llu accounting_after=%llu switch=%llu reason=%u next=%llu next_life=%llu resumed=%u lvt_before=%u lvt_held=%u lvt_restored=%u drains=%u masks=%u restores=%u rescue=%u qmiss=%llu tmiss=%llu producer=%llu producer_life=%llu resident=%u cell=%u generation=%llu drain=%llu ready=%llu received=%llu decision=%llu error=%u status=%s\n",
        (unsigned long long)probe.subject.id, (unsigned long long)probe.subject.lifecycle_generation,
        (unsigned long long)probe.generation, (unsigned long long)p->wake_sequence,
        (unsigned long long)p->notice.sequence, probe.source, probe.source_apic, probe.target,
        probe.target_apic, lapic_is_x2apic(), INT_VECTOR_RESCHEDULE, probe.gate, probe.pending_irr,
        (unsigned long long)probe.vector_before, (unsigned long long)probe.vector_after,
        (unsigned long long)probe.returned_after, (unsigned long long)probe.ticks_before,
        (unsigned long long)probe.ticks_after, (unsigned long long)probe.before.accounting_ticks,
        (unsigned long long)probe.resumed.accounting_ticks, (unsigned long long)d->sequence, d->reason,
        (unsigned long long)d->next_task, (unsigned long long)d->next_lifecycle, probe.resumed.slot,
        probe.original_lvt, probe.held_lvt, probe.restored_lvt, probe.drains,
        probe.masks, probe.restores, probe.rescue_sent,
        (unsigned long long)(probe.resumed.queue_try_misses-probe.before.queue_try_misses),
        (unsigned long long)(probe.resumed.state_try_misses-probe.before.state_try_misses),
        (unsigned long long)probe.producer.id, (unsigned long long)probe.producer.lifecycle_generation,
        probe.producer_ready, p->cell, (unsigned long long)p->cell_generation,
        (unsigned long long)probe.receipt.generation, (unsigned long long)probe.receipt.ready,
        (unsigned long long)probe.receipt.received, (unsigned long long)probe.receipt.decision,
        probe.error, ok ? "PASS" : "FAIL");
    if (size < 0 || (size_t)size >= sizeof(line)) return 1;
    serial_write_all(line);
    return ok ? 0 : 1;
}

int scheduler_ipi_test_run(void)
{
    uint32_t expected = 0;
    if (g_cpu_count < 2 || !__atomic_compare_exchange_n(&probe.busy, &expected, 1,
        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return 1;
    cpu_slot_t bsp = smp_bsp_cpu_slot();
    probe.target = (bsp + 1) % g_cpu_count;
    probe.startup_deadline = clock_monotonic_ns() + UINT64_C(5000000000);
    bool created = prepare_background() && create_fixture_workers(bsp);
    uint64_t deadline = probe.startup_deadline + UINT64_C(3000000000);
    /* Keep the supervising shell out of the runqueues during the measured
     * interval. The BSP clockevent remains active and owns this deadline. */
    if (created && !__atomic_load_n(&probe.producer_done, __ATOMIC_ACQUIRE)) {
        uint64_t now = clock_monotonic_ns();
        if (now < deadline) timer_sleep((deadline - now + 999999u) / 1000000u);
    }
    if (!created || !__atomic_load_n(&probe.producer_done, __ATOMIC_ACQUIRE)) {
        fail(9);
        cancel_subject();
    }
    uint64_t cleanup = deadline + UINT64_C(5000000000);
    bool ended = terminal(probe.subject, cleanup) && terminal(probe.producer, cleanup);
    return report_delivery(ended,cleanup,bsp);
}

static bool class_wait(uint32_t *word, uint32_t value, uint64_t deadline, bool may_yield)
{
    while (!__atomic_load_n(&probe.error,__ATOMIC_ACQUIRE) && clock_monotonic_ns()<deadline) {
        if (__atomic_load_n(word,__ATOMIC_ACQUIRE)==value) return true;
        if (may_yield) schedule_voluntary();
        else spin_cpu_relax();
    }
    return false;
}

static void class_sample(void)
{
    irq_flags_t flags=irq_save();
    cpu_slot_t slot=cpu_local_slot_raw();
    task_t *current=get_current_task();
    if (!current || slot>=g_cpu_count || !scheduler_preempt_sample(&class_test.rows[slot]) ||
        !preempt_count() || (current->flags&TASK_FLAG_IDLE) ||
        current->task_class!=(slot==probe.target ? TASK_CLASS_NORMAL : TASK_CLASS_INTERACTIVE))
        fail(20);
    else {
        class_test.classes[slot]=current->task_class;
        uint64_t bit=UINT64_C(1)<<slot;
        if (__atomic_fetch_or(&class_test.census,bit,__ATOMIC_ACQ_REL)&bit) fail(21);
    }
    irq_restore(flags);
}

/* IRQs stay enabled for the initial rendezvous, including all stack ACKs.
 * Only the NORMAL destination masks its local timer inside the final hold. */
static void class_normal(void *unused)
{
    (void)unused;
    preempt_disable();
    class_sample();
    __atomic_store_n(&class_test.pinned,1,__ATOMIC_RELEASE);
    if (!class_wait(&probe.producer_ready,1,probe.startup_deadline,false)) {
        fail(22);
        preempt_enable();
        return;
    }
    /* Drain the preparation interval through the normal preemption gate.
     * A pre-existing deferred request could otherwise run before STI and
     * take credit for an interrupt still pending in the IRR. */
    preempt_enable();
    while (clock_monotonic_ns()<probe.startup_deadline &&
           !__atomic_load_n(&probe.error,__ATOMIC_ACQUIRE)) {
        irq_disable();
        if (interrupts_reschedule_pending() || scheduler_reschedule_irq_pending() ||
            (lapic_read(RESCHEDULE_IRR) & (1u << (INT_VECTOR_RESCHEDULE % 32u)))) {
            irq_enable();
            continue;
        }
        if (cpu_local_slot_raw()!=probe.target ||
            !scheduler_preempt_sample(&class_test.rows[probe.target])) {
            irq_enable();
            fail(31);
            return;
        }
        hold_for_delivery();
        if (__atomic_load_n(&probe.phase,__ATOMIC_ACQUIRE)==PRODUCER_FINISHED) {
            /* The actual hardware interrupt must take the return path. */
            irq_enable();
            if (!class_wait(&probe.subject_done,1,probe.hold_deadline,false)) fail(23);
            irq_disable();
            if (__atomic_load_n(&probe.timer_armed,__ATOMIC_ACQUIRE)) {
                fail(24);
                restore_timer();
            }
            irq_enable();
            return;
        }
        irq_enable();
    }
    fail(25);
}

static void class_resident(void *unused)
{
    (void)unused;
    if (!class_wait(&class_test.armed,1,probe.startup_deadline,true)) {
        fail(26);
        return;
    }
    preempt_disable();
    class_sample();
    if (cpu_local_slot_raw()==class_test.source) {
        uint64_t mask=(UINT64_MAX>>(64u-g_cpu_count));
        while (__atomic_load_n(&class_test.census,__ATOMIC_ACQUIRE)!=mask &&
               !__atomic_load_n(&probe.error,__ATOMIC_ACQUIRE) &&
               clock_monotonic_ns()<probe.startup_deadline) spin_cpu_relax();
        if (__atomic_load_n(&class_test.census,__ATOMIC_ACQUIRE)!=mask ||
            !scheduler_current_task_handle(&probe.producer)) fail(27);
        if (!__atomic_load_n(&probe.error,__ATOMIC_ACQUIRE)) {
            __atomic_store_n(&probe.producer_ready,1,__ATOMIC_RELEASE);
            if (!class_wait(&probe.phase,IDLE_HELD,probe.startup_deadline,false)) fail(28);
            else publish_and_observe();
        }
        __atomic_store_n(&probe.producer_done,1,__ATOMIC_RELEASE);
    } else if (!class_wait(&probe.producer_done,1,probe.startup_deadline+UINT64_C(3000000000),false))
        fail(29);
    preempt_enable();
}

static bool create_class_workers(void)
{
    task_create_options_t options={.name="class-subject",.flags=TASK_FLAG_SYSTEM,
                                   .task_class=TASK_CLASS_INTERACTIVE};
    if (!thread_create_ex_handle(subject,NULL,&options,&probe.subject) ||
        !class_wait(&probe.phase,SUBJECT_PARKING,probe.startup_deadline,true)) return false;
    task_snapshot_t row;
    do {
        if (!scheduler_snapshot_task_by_handle(probe.subject,&row)) return false;
        if (row.state==TASK_BLOCKED && !row.on_cpu) break;
        schedule_voluntary();
    } while (clock_monotonic_ns()<probe.startup_deadline);
    if (row.state!=TASK_BLOCKED || row.on_cpu || row.last_cpu_slot!=class_test.last) return false;

    /* Keep the BSP clockevent available. Place the NORMAL observer before
     * filling every other slot with pinned INTERACTIVE residents. */
    irq_flags_t flags=irq_save();
    cpu_slot_t supervisor=cpu_local_slot_raw();
    irq_restore(flags);
    probe.target=0;
    while (probe.target<g_cpu_count && (probe.target==smp_bsp_cpu_slot() ||
           probe.target==class_test.last || probe.target==supervisor)) ++probe.target;
    if (probe.target>=g_cpu_count) return false;
    class_test.source=0;
    while (class_test.source==probe.target || class_test.source==class_test.last) ++class_test.source;
    options.name="class-normal";
    options.task_class=TASK_CLASS_NORMAL;
    options.test_cpu_plus_one=probe.target+1;
    if (!thread_create_ex_handle(class_normal,NULL,&options,&class_test.normal) ||
        !class_wait(&class_test.pinned,1,probe.startup_deadline,true)) return false;
    options.name="class-resident";
    options.task_class=TASK_CLASS_INTERACTIVE;
    options.test_cpu_plus_one=0;
    for (uint32_t i=0;i<g_cpu_count-2;++i)
        if (!thread_create_ex_handle(class_resident,NULL,&options,&class_test.peers[i])) return false;
    return true;
}

static bool report_class(void)
{
    char line[384];
    for (cpu_slot_t slot=0;slot<g_cpu_count;++slot) {
        const scheduler_preempt_sample_t *r=&class_test.rows[slot];
        int n=ksnprintf(line,sizeof(line),
            "[CLASS][CPU] slot=%u apic=%u task=%llu life=%llu class=%u quantum=%u pin=%u sequence=%llu\n",
            r->slot,r->apic,(unsigned long long)r->task,(unsigned long long)r->lifecycle,
            class_test.classes[slot],(uint32_t)r->quantum,r->count,(unsigned long long)r->sequence);
        if (n<=0 || (size_t)n>=sizeof(line)) return false;
        serial_write_all(line);
    }
    bool ok=class_test.last!=probe.source && class_test.last!=probe.target &&
        class_test.source==probe.source && class_test.source!=probe.target &&
        class_test.normal.id==probe.dispatch.task &&
        class_test.normal.lifecycle_generation==probe.dispatch.lifecycle &&
        class_test.settled_after==class_test.settled_before+1 && class_test.settled_after &&
        class_test.census==(UINT64_MAX>>(64u-g_cpu_count)) && !probe.error;
    int n=ksnprintf(line,sizeof(line),
        "[CLASS][SERVICE] schema=1 last=%u normal=%llu life=%llu prior=%llu settled=%llu census=%llu error=%u status=%s\n",
        class_test.last,(unsigned long long)class_test.normal.id,
        (unsigned long long)class_test.normal.lifecycle_generation,
        (unsigned long long)class_test.settled_before,(unsigned long long)class_test.settled_after,
        (unsigned long long)class_test.census,probe.error,ok?"PASS":"FAIL");
    if (n<=0 || (size_t)n>=sizeof(line)) return false;
    serial_write_all(line);
    return ok;
}

int scheduler_class_test_run(void)
{
    uint32_t expected=0;
    if (g_cpu_count<4 || g_cpu_count>64u || /* fixed-width laboratory census */
        !__atomic_compare_exchange_n(&probe.busy,&expected,1,false,
                                     __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return 1;
    probe.startup_deadline=clock_monotonic_ns()+UINT64_C(5000000000);
    class_test.enabled=1;
    if (prepare_background() && create_class_workers()) {
        /* The shell is one of the actual residents and supervises the
         * finite hold with interrupts enabled. No timer wake is needed. */
        __atomic_store_n(&class_test.armed,1,__ATOMIC_RELEASE);
        class_resident(NULL);
    } else fail(30);
    if (__atomic_load_n(&probe.error,__ATOMIC_ACQUIRE)) cancel_subject();
    uint64_t cleanup=probe.startup_deadline+UINT64_C(8000000000);
    bool ended=terminal(probe.subject,cleanup) && terminal(class_test.normal,cleanup);
    for (uint32_t i=0;i<g_cpu_count-2;++i)
        if (!terminal(class_test.peers[i],cleanup)) ended=false;
    bool classes=report_class();
    return report_delivery(ended,cleanup,class_test.source) || !classes;
}

/* This hold precedes the attempt. The independent D1h hold remains after
 * the last debt check. Only a real quiet idle AP can release the producer. */
bool scheduler_idle_test_hold(void)
{
    if (!idle_hold_admitted() || !pull.enabled || !begin_timer_hold()) return false;
    for (unsigned i=0;i<10000000u;++i) {
        if (__atomic_load_n(&probe.error,__ATOMIC_ACQUIRE) ||
            __atomic_load_n(&probe.cancel,__ATOMIC_ACQUIRE) ||
            clock_monotonic_ns()>=probe.hold_deadline) break;
        if (__atomic_load_n(&probe.phase,__ATOMIC_ACQUIRE)==PRODUCER_FINISHED) {
            if (!(lapic_read(RESCHEDULE_IRR)&(1u<<(INT_VECTOR_RESCHEDULE%32u)))) return true;
            fail(41);
            break;
        }
        spin_cpu_relax();
    }
    fail(42);
    restore_timer();
    return false;
}

static uint64_t pull_mask(void)
{
    return ((UINT64_MAX>>(64u-g_cpu_count))) & ~(UINT64_C(1)<<probe.target);
}

static bool pull_wait_mask(const uint64_t *word,uint64_t deadline)
{
    while (clock_monotonic_ns()<deadline && !__atomic_load_n(&probe.error,__ATOMIC_ACQUIRE)) {
        if (__atomic_load_n(word,__ATOMIC_ACQUIRE)==pull_mask()) return true;
        spin_cpu_relax();
    }
    return false;
}

static void pull_publish(void)
{
    /* With the other CPUs resident, a local wake on the subject's last
     * CPU leaves an unbound NORMAL in its real READY queue. */
    task_snapshot_t row;
    probe.source=cpu_local_slot_raw();
    probe.source_apic=lapic_get_id();
    if (!scheduler_current_task_handle(&probe.producer) || probe.source!=pull.source ||
        probe.source==probe.target || !pull_wait_mask(&pull.loaded,probe.hold_deadline)) {
        fail(43);
        return;
    }
    probe.winner=scheduler_wake_task_by_identity(probe.subject.id,
        probe.subject.lifecycle_generation,probe.generation,TASK_WAKE_SIGNAL);
    if (probe.winner!=SCHED_WAKE_WON ||
        !scheduler_snapshot_task_by_handle(probe.subject,&row) || row.on_cpu ||
        row.state!=TASK_READY || row.queue_membership!=TASK_QUEUE_RUNQ_NORMAL ||
        row.task_class!=TASK_CLASS_NORMAL || row.runqueue_slot!=probe.source ||
        row.last_cpu_slot!=probe.source || row.wake_intent.stage!=TASK_WAKE_INTENT_NONE ||
        row.wait_generation!=probe.generation || row.wake_reason!=TASK_WAKE_SIGNAL ||
        !row.runqueue_generation) {
        fail(44);
        return;
    }
    pull.ready_generation=row.runqueue_generation;
    __atomic_store_n(&probe.phase,PRODUCER_FINISHED,__ATOMIC_RELEASE);
}

/* All peers are NORMAL. They service maintenance IRQs and remain on their
 * own CPU until the subject reports actual execution or the hold fails. */
static void pull_resident(void *argument)
{
    cpu_slot_t owner=(cpu_slot_t)(uintptr_t)argument;
    while (!__atomic_load_n(&pull.armed,__ATOMIC_ACQUIRE) &&
           !__atomic_load_n(&probe.error,__ATOMIC_ACQUIRE) &&
           clock_monotonic_ns()<probe.startup_deadline) timer_sleep(1);
    if (!__atomic_load_n(&pull.armed,__ATOMIC_ACQUIRE)) { fail(45);return; }
    preempt_disable();
    irq_flags_t flags=irq_save();
    uint64_t bit=UINT64_C(1)<<owner;
    scheduler_preempt_sample_t *row=&pull.rows[owner];
    if (cpu_local_slot_raw()!=owner || owner==probe.target || !(flags&512u) ||
        !scheduler_preempt_sample(row) || row->count!=1 ||
        row->task!=pull.peers[owner].id || row->lifecycle!=pull.peers[owner].lifecycle_generation ||
        get_current_task()->task_class!=TASK_CLASS_NORMAL) fail(46);
    irq_restore(flags);
    if (__atomic_fetch_or(&pull.residents,bit,__ATOMIC_ACQ_REL)&bit) fail(47);
    if (owner==pull.source) {
        if (!pull_wait_mask(&pull.residents,probe.startup_deadline)) fail(48);
        else __atomic_store_n(&probe.producer_ready,1,__ATOMIC_RELEASE);
    }
    if (!class_wait(&probe.phase,IDLE_HELD,probe.startup_deadline,false)) fail(49);
    if (!__atomic_load_n(&probe.error,__ATOMIC_ACQUIRE)) {
        uint64_t sum=row->task, rounds=0;
        do {
            for (unsigned i=0;i<128;++i)
                sum=(sum^(sum>>23))*UINT64_C(0x9e3779b97f4a7c15)+i;
            if (!rounds++) {
                __atomic_fetch_or(&pull.loaded,bit,__ATOMIC_ACQ_REL);
                if (owner==pull.source) pull_publish();
            }
        } while (!__atomic_load_n(&probe.subject_done,__ATOMIC_ACQUIRE) &&
                 !__atomic_load_n(&probe.error,__ATOMIC_ACQUIRE) &&
                 clock_monotonic_ns()<probe.hold_deadline);
        pull.work[owner]=rounds;
        pull.sums[owner]=sum;
        if (!__atomic_load_n(&probe.subject_done,__ATOMIC_ACQUIRE)) fail(50);
    }
    if (owner==pull.source) {
        if (__atomic_load_n(&probe.error,__ATOMIC_ACQUIRE)) cancel_subject();
        __atomic_store_n(&probe.producer_done,1,__ATOMIC_RELEASE);
    }
    __atomic_fetch_or(&pull.done,bit,__ATOMIC_ACQ_REL);
    preempt_enable();
}

static bool prepare_pull(void)
{
    task_create_options_t options={.name="pull-subject",.task_class=TASK_CLASS_NORMAL,
                                   .flags=TASK_FLAG_SYSTEM};
    if (!thread_create_ex_handle(subject,NULL,&options,&probe.subject)) return false;
    task_snapshot_t row;
    for (;;) {
        if (clock_monotonic_ns()>=probe.startup_deadline ||
            __atomic_load_n(&probe.error,__ATOMIC_ACQUIRE)) return false;
        if (__atomic_load_n(&probe.phase,__ATOMIC_ACQUIRE)==SUBJECT_PARKING &&
            scheduler_snapshot_task_by_handle(probe.subject,&row) &&
            row.state==TASK_BLOCKED && row.wait_active && !row.on_cpu &&
            row.wait_generation==probe.generation && row.last_cpu_slot==pull.source) break;
        timer_sleep(1);
    }
    probe.target=0;
    while (probe.target==smp_bsp_cpu_slot() || probe.target==pull.source) ++probe.target;
    if (probe.target>=g_cpu_count) return false;
    options.name="pull-resident";
    for (cpu_slot_t slot=0;slot<g_cpu_count;++slot) {
        if (slot==probe.target) continue;
        options.test_cpu_plus_one=slot+1;
        if (!thread_create_ex_handle(pull_resident,(void *)(uintptr_t)slot,
                                     &options,&pull.peers[slot])) return false;
    }
    __atomic_store_n(&g_idle_pull_observation.target_plus_one,probe.target+1,__ATOMIC_RELEASE);
    __atomic_store_n(&probe.active,1,__ATOMIC_RELEASE);
    __atomic_store_n(&pull.armed,1,__ATOMIC_RELEASE);
    return true;
}

static bool same_identity(task_handle_t a,task_handle_t b)
{
    return a.id && a.lifecycle_generation && a.id==b.id &&
           a.lifecycle_generation==b.lifecycle_generation;
}

static int report_pull(bool ended)
{
    char line[928];
    const idle_pull_observation_t *o=&g_idle_pull_observation;
    /* Query the public store again, independently of the scheduler map.
     * Rank counts distinct peers strictly closer or earlier at equal cost. */
    uint32_t rank=1, status[CPU_TOPOLOGY_DOMAIN_COUNT];
    uint64_t domains[CPU_TOPOLOGY_DOMAIN_COUNT]={0};
    for (uint32_t d=0;d<CPU_TOPOLOGY_DOMAIN_COUNT;++d) {
        cpu_topology_mask_t mask={0};
        status[d]=cpu_topology_domain(probe.target,(cpu_topology_domain_t)d,&mask);
        if (status[d]==CPU_TOPOLOGY_OK) domains[d]=mask.words[0];
    }
    if (probe.source>=g_cpu_count || probe.target>=g_cpu_count) return 1;
    for (uint32_t i=1;i<g_cpu_count;++i) {
        uint32_t peer=(probe.target+i)%g_cpu_count, a=0, b=0;
        while (a<CPU_TOPOLOGY_DOMAIN_COUNT && !(domains[a]&(UINT64_C(1)<<peer))) ++a;
        while (b<CPU_TOPOLOGY_DOMAIN_COUNT && !(domains[b]&(UINT64_C(1)<<probe.source))) ++b;
        if (a<b || (a==b && i<(probe.source+g_cpu_count-probe.target)%g_cpu_count)) ++rank;
    }
    int payload=ksnprintf(line,sizeof(line),
        "[PULL][ORDER] smt=%llu l2=%llu llc=%llu package=%llu smt_result=%u l2_result=%u llc_result=%u package_result=%u rank=%u\n",
        (unsigned long long)domains[0],(unsigned long long)domains[1],
        (unsigned long long)domains[2],(unsigned long long)domains[3],
        status[0],status[1],status[2],status[3],rank);
    if (payload<=0 || (size_t)payload>=sizeof(line)) return 1;
    serial_write_all(line);
    bool ok=ended && !probe.error && probe.subject_done && probe.producer_done &&
        probe.producer_ready && probe.gate && !probe.rescue_sent && !probe.timer_armed &&
        probe.winner==SCHED_WAKE_WON && probe.result==TASK_WAIT_RESULT_OK &&
        probe.masks==probe.drains+1 && probe.restores==probe.masks &&
        probe.restored_lvt==probe.original_lvt && probe.held_lvt==(probe.original_lvt|APIC_TIMER_MASKED) &&
        probe.source!=probe.target && probe.source_apic!=probe.target_apic &&
        pull.loaded==pull_mask() && pull.residents==pull_mask() && pull.done==pull_mask() &&
        same_identity(probe.producer,pull.peers[probe.source]) &&
        same_identity(o->idle,probe.before.task) && same_identity(o->selected,probe.subject) &&
        same_identity(o->arrived,probe.subject) && same_identity(probe.resumed.task,probe.subject) &&
        probe.resumed.slot==probe.target && probe.resumed.apic==probe.target_apic &&
        probe.before.slot==probe.target && probe.before.apic==probe.target_apic &&
        probe.vector_before==probe.vector_after && probe.returned_after==probe.vector_after &&
        probe.ticks_before==probe.ticks_after && probe.before.received==probe.resumed.received &&
        probe.before.accounting_ticks==probe.resumed.accounting_ticks &&
        o->attempts==1 && o->quiet && o->ready && !o->local_count && o->source==probe.source &&
        !o->pass && o->budget==3*g_cpu_count+1 &&
        o->budget-o->remaining==g_cpu_count+rank+1 &&
        o->membership==pull.ready_generation && o->membership && o->moved==o->membership+1 &&
        o->detached==o->moved+1 && o->assigned==o->previous+1 && o->finished==o->assigned;
    for (cpu_slot_t slot=0;slot<g_cpu_count;++slot) {
        if (slot==probe.target) continue;
        const scheduler_preempt_sample_t *r=&pull.rows[slot];
        if (!pull.work[slot]) ok=false;
        int n=ksnprintf(line,sizeof(line),
            "[PULL][PEER] slot=%u apic=%u task=%llu life=%llu pin=%u rounds=%llu sum=%llu\n",
            r->slot,r->apic,(unsigned long long)r->task,(unsigned long long)r->lifecycle,
            r->count,(unsigned long long)pull.work[slot],(unsigned long long)pull.sums[slot]);
        if (n<=0 || (size_t)n>=sizeof(line)) return 1;
        serial_write_all(line);
    }
    int n=ksnprintf(line,sizeof(line),
        "[PULL][PATH] schema=2 source=%u source_apic=%u destination=%u apic=%u x2=%u producer=%llu producer_life=%llu idle=%llu idle_life=%llu task=%llu life=%llu wait=%llu generation=%llu quiet=%u attempts=%u local=%u ready=%u queue=%u budget=%u remaining=%u pass=%u selected=%llu selected_life=%llu membership=%llu moved=%llu detached=%llu previous=%llu assigned=%llu finished=%llu arrived=%llu arrived_life=%llu resumed=%u running=%llu running_life=%llu loaded=%llu\n",
        probe.source,probe.source_apic,probe.target,probe.target_apic,lapic_is_x2apic(),
        (unsigned long long)probe.producer.id,(unsigned long long)probe.producer.lifecycle_generation,
        (unsigned long long)o->idle.id,(unsigned long long)o->idle.lifecycle_generation,
        (unsigned long long)probe.subject.id,(unsigned long long)probe.subject.lifecycle_generation,
        (unsigned long long)probe.generation,(unsigned long long)pull.ready_generation,
        o->quiet,o->attempts,o->local_count,o->ready,o->source,o->budget,o->remaining,o->pass,
        (unsigned long long)o->selected.id,(unsigned long long)o->selected.lifecycle_generation,
        (unsigned long long)o->membership,(unsigned long long)o->moved,(unsigned long long)o->detached,
        (unsigned long long)o->previous,(unsigned long long)o->assigned,(unsigned long long)o->finished,
        (unsigned long long)o->arrived.id,(unsigned long long)o->arrived.lifecycle_generation,
        probe.resumed.slot,(unsigned long long)probe.resumed.task.id,
        (unsigned long long)probe.resumed.task.lifecycle_generation,(unsigned long long)pull.loaded);
    if (n<=0 || (size_t)n>=sizeof(line)) return 1;
    serial_write_all(line);
    n=ksnprintf(line,sizeof(line),
        "[PULL][RESULT] ipi_before=%llu ipi_after=%llu returned=%llu timer_before=%llu timer_after=%llu accounting_before=%llu accounting_after=%llu received_before=%llu received_after=%llu lvt_before=%u lvt_held=%u lvt_restored=%u initial=%u divide=%u drains=%u masks=%u restores=%u rescue=%u error=%u status=%s\n",
        (unsigned long long)probe.vector_before,(unsigned long long)probe.vector_after,
        (unsigned long long)probe.returned_after,(unsigned long long)probe.ticks_before,
        (unsigned long long)probe.ticks_after,(unsigned long long)probe.before.accounting_ticks,
        (unsigned long long)probe.resumed.accounting_ticks,(unsigned long long)probe.before.received,
        (unsigned long long)probe.resumed.received,probe.original_lvt,probe.held_lvt,probe.restored_lvt,
        probe.initial_count,probe.divide,probe.drains,probe.masks,probe.restores,probe.rescue_sent,
        probe.error,ok?"PASS":"FAIL");
    if (n<=0 || (size_t)n>=sizeof(line)) return 1;
    serial_write_all(line);
    return ok ? 0 : 1;
}

int scheduler_idle_test_run(void)
{
    uint32_t expected=0;
    if (g_cpu_count<4 || g_cpu_count>64u || /* fixed-width laboratory census */
        !__atomic_compare_exchange_n(&probe.busy,&expected,1,false,
                                     __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return 1;
    probe.startup_deadline=clock_monotonic_ns()+UINT64_C(5000000000);
    pull.enabled=1;
    bool prepared=prepare_background() && prepare_pull();
    uint64_t deadline=probe.startup_deadline+UINT64_C(3000000000);
    if (prepared) {
        /* The INTERACTIVE shell must leave before the NORMAL trial. */
        uint64_t now=clock_monotonic_ns();
        if (now<deadline) timer_sleep((deadline-now+999999u)/1000000u);
    }
    if (!prepared || !__atomic_load_n(&probe.producer_done,__ATOMIC_ACQUIRE)) {
        fail(51);
        cancel_subject();
    }
    uint64_t cleanup=deadline+UINT64_C(5000000000);
    bool ended=terminal(probe.subject,cleanup);
    for (cpu_slot_t i=0;i<g_cpu_count;++i)
        if (!terminal(pull.peers[i],cleanup)) ended=false;
    if (__atomic_load_n(&probe.timer_armed,__ATOMIC_ACQUIRE)) {
        fail(52);
        cancel_subject();
        while (__atomic_load_n(&probe.timer_armed,__ATOMIC_ACQUIRE) &&
               clock_monotonic_ns()<cleanup) timer_sleep(1);
        if (__atomic_load_n(&probe.timer_armed,__ATOMIC_ACQUIRE))
            kpanic("SELFTEST: idle pull timer rescue deadline expired");
    }
    __atomic_store_n(&probe.active,0,__ATOMIC_RELEASE);
    __atomic_store_n(&g_idle_pull_observation.target_plus_one,0,__ATOMIC_RELEASE);
    return report_pull(ended);
}
