#include "timer_test.h"
#include "preempt.h"
#include "clock.h"
#include "scheduler.h"
#include "../apic/lapic.h"
#include "../drivers/timer.h"
#include "../memory/guard_probe.h"
#include "../smp/cpu_local.h"

#define READ(x) __atomic_load_n(&(x), __ATOMIC_ACQUIRE)
#define WRITE(x,v) __atomic_store_n(&(x), (v), __ATOMIC_RELEASE)
#define U(x) ((unsigned long long)(x))
#define BACKLOG (2u * TIMER_CLAIM_BUDGET + 1u)

enum { ACTOR = HOBBYOS_MAX_CPUS, PEER, MOBILE, OCCUPANT, SENDER, SUBJECTS };
typedef struct {
    task_handle_t handle, observed;
    uint32_t role, mask, slot, apic, done, cleanup;
    timer_observation_t sleep;
    timer_local_snapshot_t bsp;
} subject_t;

typedef struct {
    timer_handle_t handle;
    uint32_t slot, apic, position;
    uint64_t poll;
} callback_t;

/* One invocation per boot. Even a failed rendezvous leaves all pointers
 * valid. No later invocation may reuse a context in an ambiguous state. */
static struct {
    subject_t subjects[SUBJECTS];
    uint32_t used, error, ready, go, bsp, first, second, sequence, count;
    uint64_t run, deadline, start, until, occupied, migrated, vacated;
    timer_local_snapshot_t baseline;
    uint32_t pending_ready, cancelled, duplicate, observer, entered, attempted;
    uint32_t claimed, returned, late, seen, cancel_slot, cancel_apic;
    uint64_t callback_begin, cancellation, callback_end;
    timer_handle_t pending, inflight, peer_handle;
    timer_lock_trial_t lock;
    callback_t callbacks[BACKLOG];
    uint32_t callback_count, peer_count, migrated_signal, send;
    timer_observation_t remote;
} trial;

static void reject(uint32_t reason)
{
    uint32_t expected = 0;
    __atomic_compare_exchange_n(&trial.error, &expected, reason, false,
                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static bool running(void)
{
    if (READ(trial.error)) return false;
    if (timer_get_uptime_ms() < trial.deadline) return true;
    reject(1);
    return false;
}

static uint32_t bit(cpu_slot_t slot)
{
    return slot < 32 ? UINT32_C(1) << slot : 0;
}

static bool same(task_handle_t a, task_handle_t b)
{
    return a.id && a.id == b.id && a.lifecycle_generation &&
           a.lifecycle_generation == b.lifecycle_generation;
}

static bool physical(uint32_t *slot, uint32_t *apic)
{
    if (irq_is_enabled() || !cpu_local_current_slot(slot) || *slot >= g_cpu_count) return false;
    *apic = lapic_get_id();
    return *apic == g_cpus[*slot].apic_id;
}

static bool observe(subject_t *s)
{
    irq_flags_t flags = irq_save();
    scheduler_preempt_sample_t sample;
    task_t *task = get_current_task();
    bool ok = physical(&s->slot, &s->apic) && scheduler_preempt_sample(&sample) &&
        sample.sequence && sample.slot == s->slot && sample.apic == s->apic &&
        task && task->on_cpu && task->current_cpu_slot == s->slot &&
        task->id == sample.task && task->lifecycle_generation == sample.lifecycle &&
        !task->test_cpu_plus_one && task->affinity.restricted &&
        task->affinity.allowed.words[0] == s->mask && (s->mask & bit(s->slot));
    if (ok) s->observed = (task_handle_t){sample.task, sample.lifecycle};
    irq_restore(flags);
    return ok;
}

static void finish_wait(subject_t *s, timer_observation_t *r, task_wait_result_t result,
                        uint32_t number)
{
    if (result != TASK_WAIT_RESULT_TIMEOUT) { reject(2); return; }
    while (!READ(r->released) && running()) schedule_voluntary();
    if (!READ(r->released)) return;
    r->result = result;
    irq_flags_t flags = irq_save();
    task_t *task = get_current_task();
    task_wake_intent_t wake = task->wake_intent;
    r->enqueue = task->test_timeout_queue;
    r->publications = task->test_timeout_publications;
    irq_restore(flags);
    r->target = wake.destination_slot;
    r->cell = wake.cell_generation;
    r->reason = wake.reason;
    task_snapshot_t state;
    if (!scheduler_snapshot_task_by_handle(s->observed, &state)) { reject(3); return; }
    r->acquires = state.timer_ref_acquires;
    r->releases = state.timer_ref_releases;
    r->refs = state.task_wake_timer_refs;
    if (!READ(r->armed) || !same(r->task, s->observed) || !same(wake.owner, r->task) ||
        r->wait != wake.wait_generation || r->wait != state.wait_generation ||
        wake.stage != TASK_WAKE_INTENT_NONE || r->reason != TASK_WAKE_TIMEOUT ||
        wake.producer_slot != r->dispatch || r->status != SCHED_WAKE_WON ||
        r->arm != r->owner || r->owner != timers_handle_owner(r->handle) ||
        r->owner != r->dispatch || r->arm_apic != r->dispatch_apic ||
        r->dispatch_apic != g_cpus[r->owner].apic_id ||
        !(bit(r->target) & s->mask) || r->target != r->enqueue ||
        !(bit(r->resume) & s->mask) || r->resume_apic != g_cpus[r->resume].apic_id ||
        r->assigned > r->armed_ms || r->deadline - r->assigned != (s->role == MOBILE ? 100u : 750u) ||
        r->deadline < r->armed_ms || r->dispatched_ms < r->deadline ||
        r->resumed_ms < r->dispatched_ms || r->refs || !r->pins ||
        r->acquires != number || r->releases != number || r->publications != number ||
        (r->dispatch != r->target && !r->cell)) reject(4);
}

static void local_sleep(subject_t *s)
{
    __atomic_add_fetch(&trial.ready, 1, __ATOMIC_RELEASE);
    if (s->slot == trial.bsp) {
        while (READ(trial.ready) != g_cpu_count && running()) spin_cpu_relax();
        irq_flags_t flags = irq_save();
        trial.start = timer_get_uptime_ms();
        if (!timer_clockevent_local_snapshot(trial.bsp, &trial.baseline)) reject(5);
        if (g_cpu_count > 1) {
            trial.until = trial.start + 4000u;
            if (!timers_test_pause_bsp(trial.until)) reject(6);
        }
        WRITE(trial.go, 1);
        irq_restore(flags);
    }
    while (!READ(trial.go) && running()) spin_cpu_relax();
    if (!running()) return;
    task_wait_result_t result = timers_test_sleep(750u, &s->sleep);
    if (!timer_clockevent_local_snapshot(trial.bsp, &s->bsp)) reject(7);
    finish_wait(s, &s->sleep, result, 1);
    if (s->slot != s->sleep.owner || s->sleep.resume != s->slot) reject(8);
    if (s->slot != trial.bsp &&
        (s->sleep.resumed_ms >= trial.until || s->bsp.polls != trial.baseline.polls ||
         s->bsp.maintenance <= trial.baseline.maintenance ||
         s->bsp.services <= trial.baseline.services ||
         s->bsp.paused <= trial.baseline.paused)) reject(9);
}

static void unexpected(void *context)
{
    (void)context;
    WRITE(trial.late, 1);
    reject(10);
}

static void cancel_pending(void)
{
    trial.cancelled = timers_cancel(trial.pending);
    trial.duplicate = timers_cancel(trial.pending);
    if (trial.cancelled != TIMER_CANCELLED || trial.duplicate != TIMER_CANCEL_NOT_FOUND)
        reject(11);
}

static void cancel_running(void)
{
    irq_flags_t flags = irq_save();
    if (!physical(&trial.cancel_slot, &trial.cancel_apic)) reject(12);
    trial.seen = timers_test_dispatch_active(trial.inflight);
    trial.claimed = timers_cancel(trial.inflight);
    trial.cancellation = timer_get_uptime_ms();
    if (!trial.seen || trial.claimed != TIMER_CANCEL_ALREADY_CLAIMED || READ(trial.returned))
        reject(13);
    WRITE(trial.attempted, 1);
    irq_restore(flags);
}

static void inflight_callback(void *context)
{
    uint32_t slot, apic;
    if (context != &trial || !physical(&slot, &apic) || slot != trial.first ||
        READ(trial.entered)) reject(14);
    trial.callback_begin = timer_get_uptime_ms();
    WRITE(trial.entered, 1);
    if (g_cpu_count == 1) cancel_running();
    while (!READ(trial.attempted) && timer_get_uptime_ms() - trial.callback_begin < 2000u)
        spin_cpu_relax();
    trial.callback_end = timer_get_uptime_ms();
    if (!READ(trial.attempted) || trial.callback_end - trial.callback_begin >= 2000u) reject(15);
    WRITE(trial.returned, 1);
}

static void independent_callback(void *context)
{
    uint32_t slot, apic;
    if (context != &trial.lock || !physical(&slot, &apic) || slot != trial.second ||
        !READ(trial.lock.linked) || __atomic_add_fetch(&trial.peer_count, 1, __ATOMIC_RELEASE) != 1)
        reject(16);
}

static void peer(void)
{
    struct timer_node *reserved = timers_test_reserve();
    if (!reserved) { reject(17); return; }
    while (!READ(trial.pending_ready) && running()) schedule_voluntary();
    if (running()) cancel_pending();
    irq_flags_t flags = irq_save();
    uint64_t entry = timer_get_uptime_ms();
    WRITE(trial.lock.waiting, 1);
    while (!READ(trial.lock.held) && timer_get_uptime_ms() - entry < 2000u) spin_cpu_relax();
    if (!READ(trial.lock.held) ||
        !timers_test_publish_reserved(&reserved, independent_callback, &trial.lock, &trial.peer_handle) ||
        timers_handle_owner(trial.peer_handle) != trial.second ||
        !timers_test_handle_present(trial.peer_handle, NULL) || READ(trial.lock.unlocked)) reject(18);
    else {
        trial.lock.published = timer_get_uptime_ms();
        WRITE(trial.lock.linked, 1);
    }
    irq_restore(flags);
    timers_test_discard(reserved);
    preempt_disable();
    WRITE(trial.observer, 1);
    while (!READ(trial.entered) && running()) spin_cpu_relax();
    if (READ(trial.entered)) cancel_running();
    preempt_enable();
    while (!READ(trial.peer_count) && running()) schedule_voluntary();
}

static void ordered_callback(void *context)
{
    callback_t *row = context;
    timer_local_snapshot_t local;
    if (!physical(&row->slot, &row->apic) || row->slot != trial.first ||
        !timer_clockevent_local_snapshot(row->slot, &local)) { reject(19); return; }
    row->poll = local.polls;
    row->position = READ(trial.callback_count) + 1u;
    if (row->position > BACKLOG || row != &trial.callbacks[row->position - 1u] ||
        timers_handle_owner(row->handle) != row->slot ||
        (row->position > 1 && row[-1].poll >= row->poll)) reject(20);
    WRITE(trial.callback_count, row->position);
}

static void backlog(void)
{
    struct timer_node *reserved[BACKLOG] = {0};
    for (unsigned i = 0; i < BACKLOG; ++i)
        if (!(reserved[i] = timers_test_reserve())) { reject(21); break; }
    irq_flags_t flags = irq_save();
    for (unsigned i = 0; i < BACKLOG && !READ(trial.error); ++i) {
        callback_t *row = &trial.callbacks[i];
        if (!timers_test_publish_reserved(&reserved[i], ordered_callback, row, &row->handle))
            reject(22);
    }
    irq_restore(flags);
    for (unsigned i = 0; i < BACKLOG; ++i) timers_test_discard(reserved[i]);
    while (READ(trial.callback_count) != BACKLOG && running()) schedule_voluntary();
}

static void actor(void)
{
    if (!timers_add_callback(60000u, unexpected, &trial, &trial.pending)) { reject(23); return; }
    WRITE(trial.pending_ready, 1);
    if (g_cpu_count == 1) cancel_pending();
    else {
        while (!READ(trial.lock.waiting) && running()) schedule_voluntary();
        if (running() && !timers_test_hold_local(&trial.lock)) reject(24);
        while (!READ(trial.observer) && running()) schedule_voluntary();
    }
    if (!running()) return;
    if (!timers_add_callback(15u, inflight_callback, &trial, &trial.inflight)) reject(25);
    while (!READ(trial.returned) && running()) schedule_voluntary();
    if (running() && timers_cancel(trial.inflight) != TIMER_CANCEL_NOT_FOUND) reject(26);
    if (running()) backlog();
}

static void occupy(void)
{
    timer_observation_t *r = &trial.subjects[MOBILE].sleep;
    preempt_disable();
    WRITE(trial.occupied, timer_get_uptime_ms());
    if (!irq_is_enabled() || !READ(r->armed) || !timers_test_set_claim_hold(r->task.id, false))
        reject(27);
    while (!READ(trial.migrated_signal) && running()) spin_cpu_relax();
    trial.vacated = timer_get_uptime_ms();
    preempt_enable();
}

/* An independent timer producer outside the mask must exercise real remote
 * publication. Its arm follows observation of the off-CPU wait generation. */
static void sender(void)
{
    subject_t *s = &trial.subjects[MOBILE];
    while (!READ(trial.send) && running()) schedule_voluntary();
    while (running()) {
        task_snapshot_t state;
        if (scheduler_snapshot_task_by_handle(s->observed, &state) &&
            state.state == TASK_SLEEPING && state.wait_active && !state.on_cpu &&
            state.wait_generation == s->sleep.wait + 1 && state.task_wake_timer_refs == 0) {
            if (!timers_test_remote_arm(s->observed, state.wait_generation, 100, &trial.remote))
                reject(28);
            return;
        }
        schedule_voluntary();
    }
}

static void mobile(subject_t *s)
{
    if (!timers_test_set_claim_hold(s->observed.id, true)) { reject(29); return; }
    task_wait_result_t result = timers_test_sleep(100, &s->sleep);
    trial.migrated = timer_get_uptime_ms();
    WRITE(trial.migrated_signal, 1);
    finish_wait(s, &s->sleep, result, 1);
    if (s->sleep.owner == s->sleep.resume || s->sleep.resumed_ms < READ(trial.occupied)) reject(30);
    if (!running()) return;
    scheduler_wait_admission_t admission;
    task_block_token_t token;
    if (!scheduler_wait_admit(&admission, 0)) { reject(31); return; }
    irq_flags_t flags = irq_save();
    if (!scheduler_prepare_block(NULL, TASK_SLEEPING, TASK_WAIT_TIMER_SLEEP, 0, &token, &admission)) {
        irq_restore(flags);
        reject(32);
        return;
    }
    WRITE(trial.send, 1);
    result = scheduler_commit_block(&token);
    timer_observation_t *r = &trial.remote;
    if (!physical(&r->resume, &r->resume_apic)) reject(33);
    r->resumed_ms = timer_get_uptime_ms();
    irq_restore(flags);
    finish_wait(s, r, result, 2);
    if (r->owner != trial.bsp || !r->cell || r->owner == r->enqueue ||
        r->wait != s->sleep.wait + 1) reject(34);
}

static void cleanup(void *context)
{
    subject_t *s = context;
    if (__atomic_add_fetch(&s->cleanup, 1, __ATOMIC_RELEASE) != 1) reject(35);
}

static void worker(void *context)
{
    subject_t *s = context;
    if (!observe(s)) reject(36);
    if (running()) {
        if (s->role < HOBBYOS_MAX_CPUS) local_sleep(s);
        else if (s->role == ACTOR) actor();
        else if (s->role == PEER) peer();
        else if (s->role == MOBILE) mobile(s);
        else if (s->role == OCCUPANT) occupy();
        else if (s->role == SENDER) sender();
        else reject(37);
    }
    WRITE(s->done, 1);
}

static bool launch(uint32_t role, uint32_t mask)
{
    if (!running()) return false;
    subject_t *s = &trial.subjects[role];
    s->role = role;
    s->mask = mask;
    cpu_topology_mask_t copy = {.words = {mask}};
    task_create_options_t options = {.name = "timer-subject", .task_class = TASK_CLASS_NORMAL,
        .flags = TASK_FLAG_SYSTEM | TASK_FLAG_KILL_PROTECTED, .affinity = &copy,
        .cleanup_fn = cleanup, .cleanup_ctx = s};
    if (!thread_create_ex_handle(worker, s, &options, &s->handle)) {
        reject(100 + role);
        return false;
    }
    ++trial.count;
    return true;
}

static bool complete(uint32_t role)
{
    subject_t *s = &trial.subjects[role];
    while (!READ(s->done) && running()) timer_sleep(5);
    if (!READ(s->done) || !same(s->handle, s->observed)) reject(38);
    return running();
}

static void exercise(void)
{
    uint32_t allowed = 0;
    trial.first = trial.bsp;
    trial.second = trial.bsp;
    for (cpu_slot_t slot = 0; slot < g_cpu_count; ++slot) {
        if (slot != trial.bsp) {
            if (trial.first == trial.bsp) trial.first = slot;
            else if (trial.second == trial.bsp) trial.second = slot;
            allowed |= bit(slot);
        }
        if (!launch(slot, bit(slot))) return;
    }
    uint64_t last_arm = 0, first_due = UINT64_MAX;
    for (cpu_slot_t slot = 0; slot < g_cpu_count; ++slot) {
        if (!complete(slot)) return;
        timer_observation_t *r = &trial.subjects[slot].sleep;
        if (r->armed_ms > last_arm) last_arm = r->armed_ms;
        if (r->deadline < first_due) first_due = r->deadline;
    }
    if (last_arm >= first_due || trial.subjects[trial.bsp].sleep.dispatched_ms < trial.until)
        reject(39);
    if (!launch(ACTOR, bit(trial.first))) return;
    if (g_cpu_count > 1 && !launch(PEER, bit(trial.second))) return;
    if (!complete(ACTOR)) return;
    if (g_cpu_count > 1) {
        if (!complete(PEER) || !launch(MOBILE, allowed)) return;
        timer_observation_t *r = &trial.subjects[MOBILE].sleep;
        while (!READ(r->armed) && running()) timer_sleep(2);
        if (!running() || !launch(SENDER, bit(trial.bsp)) ||
            !launch(OCCUPANT, bit(r->owner))) return;
        if (!complete(MOBILE) || !complete(OCCUPANT) || !complete(SENDER)) return;
    }
    if (!timers_validate() || !timer_clockevent_validate() || READ(trial.late)) reject(40);
}

static bool retire(void)
{
    uint64_t end = timer_get_uptime_ms() + 10000u;
    do {
        scheduler_reap_zombies(0);
        bool all = true;
        for (unsigned i = 0; i < SUBJECTS; ++i) {
            subject_t *s = &trial.subjects[i];
            if (!s->handle.id) continue;
            task_snapshot_t task;
            if (!READ(s->done) || READ(s->cleanup) != 1 ||
                scheduler_snapshot_task_by_handle(s->handle, &task)) {
                all = false;
                break;
            }
        }
        if (all && scheduler_test_retirements_complete())
            return timer_get_uptime_ms() < end;
        timer_sleep(10);
    } while (timer_get_uptime_ms() < end);
    return false;
}

#define EMIT(tag, format, ...) do { \
    if (!stack_test_emit("[TIMER_BASE][" tag "] seq=%u run=%llu " format "\n", \
                         ++trial.sequence, U(trial.run), __VA_ARGS__)) reject(41); \
} while (0)

static void report_wait(subject_t *s, timer_observation_t *r, uint32_t number)
{
    EMIT("WAIT", "role=%u number=%u task=%llu life=%llu wait=%llu id=%llu generation=%llu mask=%u "
         "arm=%u arm_apic=%u owner=%u dispatch=%u dispatch_apic=%u target=%u enqueue=%u cell=%llu "
         "resume=%u resume_apic=%u assigned=%llu armed=%llu deadline=%llu due=%llu resumed=%llu "
         "reason=%u result=%u winner=%u pins=%u refs=%u acquired=%llu released=%llu publications=%llu",
         s->role, number, U(r->task.id), U(r->task.lifecycle_generation), U(r->wait),
         U(r->handle.id), U(r->handle.generation), s->mask, r->arm, r->arm_apic, r->owner,
         r->dispatch, r->dispatch_apic, r->target, r->enqueue, U(r->cell), r->resume,
         r->resume_apic, U(r->assigned), U(r->armed_ms), U(r->deadline), U(r->dispatched_ms), U(r->resumed_ms),
         r->reason, r->result, r->status, r->pins, r->refs, U(r->acquires), U(r->releases),
         U(r->publications));
}

static void report(void)
{
    timer_local_snapshot_t *b = &trial.baseline;
    EMIT("WINDOW", "bsp=%u start=%llu until=%llu polls=%llu paused=%llu maintenance=%llu services=%llu",
         trial.bsp, U(trial.start), U(trial.until), U(b->polls), U(b->paused),
         U(b->maintenance), U(b->services));
    for (unsigned i = 0; i < SUBJECTS; ++i) {
        subject_t *s = &trial.subjects[i];
        if (!s->handle.id) continue;
        EMIT("TASK", "role=%u task=%llu life=%llu mask=%u slot=%u apic=%u done=%u cleanup=%u",
             i, U(s->handle.id), U(s->handle.lifecycle_generation), s->mask, s->slot,
             s->apic, READ(s->done), READ(s->cleanup));
        if (i < g_cpu_count) {
            report_wait(s, &s->sleep, 1);
            timer_local_snapshot_t local;
            if (!timer_clockevent_local_snapshot(i, &local)) { reject(42); return; }
            EMIT("LOCAL", "slot=%u ticks=%llu polls=%llu busy=%llu paused=%llu regressions=%llu "
                 "maintenance=%llu services=%llu bsp_polls=%llu bsp_paused=%llu bsp_global=%llu bsp_services=%llu",
                 i, U(local.ticks), U(local.polls), U(local.busy), U(local.paused), U(local.regressions),
                 U(local.maintenance), U(local.services), U(s->bsp.polls), U(s->bsp.paused),
                 U(s->bsp.maintenance), U(s->bsp.services));
        } else if (i == MOBILE) {
            report_wait(s, &s->sleep, 1);
            report_wait(s, &trial.remote, 2);
            EMIT("MIGRATION", "occupied=%llu migrated=%llu vacated=%llu",
                 U(READ(trial.occupied)), U(trial.migrated), U(trial.vacated));
        }
    }
    if (g_cpu_count > 1) {
        EMIT("LOCK", "a=%u b=%u begin=%llu linked=%llu end=%llu held=%u confirmed=%u unlocked=%u "
             "id=%llu generation=%llu callbacks=%u", trial.first, trial.second,
             U(trial.lock.begin), U(trial.lock.published), U(trial.lock.end), READ(trial.lock.held),
             READ(trial.lock.linked), READ(trial.lock.unlocked), U(trial.peer_handle.id),
             U(trial.peer_handle.generation), READ(trial.peer_count));
    }
    EMIT("CANCEL", "owner=%u actor=%u apic=%u pending=%llu pending_gen=%llu cancelled=%u duplicate=%u "
         "inflight=%llu active_gen=%llu entered=%llu attempt=%llu end=%llu seen=%u claimed=%u "
         "attempted=%u returned=%u late=%u", trial.first, trial.cancel_slot, trial.cancel_apic,
         U(trial.pending.id), U(trial.pending.generation), trial.cancelled, trial.duplicate,
         U(trial.inflight.id), U(trial.inflight.generation), U(trial.callback_begin),
         U(trial.cancellation), U(trial.callback_end), trial.seen, trial.claimed,
         READ(trial.attempted), READ(trial.returned), READ(trial.late));
    for (uint32_t i = 0; i < BACKLOG; ++i) {
        callback_t *r = &trial.callbacks[i];
        EMIT("CALLBACK", "position=%u id=%llu generation=%llu slot=%u apic=%u poll=%llu",
             r->position, U(r->handle.id), U(r->handle.generation), r->slot, r->apic, U(r->poll));
    }
}

int timer_bases_test_run(void)
{
    if (__atomic_exchange_n(&trial.used, 1, __ATOMIC_ACQ_REL) ||
        (g_cpu_count != 1 && g_cpu_count < 3) || g_cpu_count > 32u) /* fixed-width laboratory affinity schema */
        return 1;
    trial.run = clock_monotonic_ns();
    trial.bsp = smp_bsp_cpu_slot();
    trial.deadline = timer_get_uptime_ms() + 45000u;
    exercise();
    if (READ(trial.error)) (void)timers_test_set_claim_hold(TASK_ID_INVALID, false);
    bool retired = retire();
    if (!retired) reject(43);
    if (retired && !READ(trial.error)) report();
    EMIT("RESULT", "schema=1 cpus=%u x2=%u subjects=%u retired=%u error=%u status=%s",
         g_cpu_count, lapic_is_x2apic(), trial.count, retired, READ(trial.error),
         READ(trial.error) ? "FAIL" : "PASS");
    return READ(trial.error) ? 1 : 0;
}
