/* Deterministic hosted checks of the actual recorder and ticket-lock code. */
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../kernel/src/core/concurrency_measurement.h"
#include "../kernel/src/core/clocksource.h"
#include "../kernel/src/core/spinlock.h"
#include "../kernel/src/timer/hpet.h"

static _Thread_local bool enabled = true;
static _Thread_local uint32_t slot;
static uint64_t synthetic_ns;
static uint64_t epoch = 2;
static bool clock_valid = true;
static spinlock_t selected;
static pthread_barrier_t barrier;
static uint64_t protected_count;
uint32_t g_cpu_count = 4;
irq_flags_t irq_save(void) { irq_flags_t f = enabled ? 512 : 0; enabled = false; return f; }
void irq_restore(irq_flags_t f) { enabled = (f & 512) != 0; }
bool irq_is_enabled(void) { return enabled; }
bool smp_current_cpu_slot(cpu_slot_t *out) { *out = slot; return true; }
/* Current accessor boundary; historical lookup fixtures remain explicit. */
bool cpu_local_current_slot(cpu_slot_t *out) { return smp_current_cpu_slot(out); }

clocksource_id_t clocksource_current(void) { return CLOCKSOURCE_KVM; }
uint64_t clocksource_epoch(void) { return epoch; }
uint64_t hpet_period_fs(void) { return 10000000; }
bool hpet_read_clock_sample(hpet_clock_sample_t *out) { (void)out; return false; }
bool clocksource_read_local(cpu_slot_t cpu, clocksource_sample_t *out)
{
    *out = (clocksource_sample_t){.cpu=cpu, .source=CLOCKSOURCE_KVM, .epoch=epoch,
        .ns=__atomic_add_fetch(&synthetic_ns, 10, __ATOMIC_RELAXED)};
    return clock_valid;
}
static task_handle_t identity = {.id=11, .lifecycle_generation=7};
static uint64_t initial_wait = 1;
static void start(void)
{
    assert(concurrency_measurement_prepare(&identity, &initial_wait, 1));
    irq_flags_t f = irq_save();
    assert(concurrency_measurement_activate(&selected));
    irq_restore(f);
}
static const concurrency_snapshot_t *finish(void)
{
    concurrency_measurement_close();
    const concurrency_snapshot_t *s = concurrency_measurement_snapshot();
    assert(s && !irq_is_enabled() == false);
    return s;
}
static void *contender(void *opaque)
{
    slot = (uint32_t)(uintptr_t)opaque;
    pthread_barrier_wait(&barrier);
    for (unsigned i = 0; i < 2000; ++i) {
        irq_flags_t f = spin_lock_irqsave(&selected);
        ++protected_count;
        assert(!spin_trylock(&selected));
        uint64_t tick = concurrency_measurement_tick_begin(slot);
        concurrency_interval_t interval = concurrency_measurement_account_begin(tick);
        concurrency_measurement_account_end(interval);
        if (i % 4 == 0) concurrency_measurement_tick_skip(tick, true, false);
        else if (i % 4 == 1) concurrency_measurement_tick_skip(tick, false, true);
        else if (i % 4 == 2) concurrency_measurement_tick_skip(tick, false, false);
        else concurrency_measurement_tick_complete(tick);
        spin_unlock_irqrestore(&selected, f);
        assert(enabled);
    }
    return NULL;
}
static void concurrency(void)
{
    pthread_t threads[4];
    start();
    assert(!concurrency_measurement_prepare(&identity, &initial_wait, 1));
    assert(!concurrency_measurement_snapshot());
    assert(!concurrency_measurement_release());
    assert(!concurrency_measurement_abort_prepared());
    assert(!pthread_barrier_init(&barrier, NULL, 4));
    for (uintptr_t i = 0; i < 4; ++i) assert(!pthread_create(threads+i, NULL, contender, (void *)i));
    for (unsigned i = 0; i < 4; ++i) assert(!pthread_join(threads[i], NULL));
    assert(!pthread_barrier_destroy(&barrier));
    const concurrency_snapshot_t *s = finish();
    uint64_t contended = 0;
    for (unsigned i = 0; i < 4; ++i) {
        const concurrency_cpu_t *c = &s->cpu[i];
        assert(c->blocking_attempts == 2000 && c->blocking_completions == 2000);
        assert(c->try_attempts == 2000 && c->try_failures == 2000 && !c->try_successes);
        assert(c->eligible_ticks == 2000 && c->gate_skips == 500 && c->no_request == 500);
        assert(c->irq_try_misses == 500 && c->accounting_calls == 2000 && c->intervals == 2000);
        assert(c->decision_ticks == 500);
        assert(c->maximum_distance <= 3);
        for (unsigned j = 0; j < c->intervals; ++j) assert(c->account[j].valid);
        contended += c->contended;
    }
    assert(contended && protected_count == 8000 && !s->dropped && !s->invalid);
    assert(concurrency_measurement_release());
}
static void boundaries(void)
{
    start();
    irq_flags_t f = irq_save();
    uint64_t token = concurrency_measurement_lock_begin(&selected, false);
    assert(token);
    concurrency_measurement_close();
    assert(!enabled && !concurrency_measurement_snapshot());
    assert(!concurrency_measurement_prepare(&identity, &initial_wait, 1));
    assert(!concurrency_measurement_release());
    concurrency_measurement_lock_ticket(token, 1);
    concurrency_measurement_lock_end(token, false, true);
    assert(concurrency_measurement_snapshot()->cpu[0].blocking_completions == 1);
    assert(concurrency_measurement_release());
    irq_restore(f);
    start();
    f = irq_save();
    uint64_t current = concurrency_measurement_lock_begin(&selected, true);
    concurrency_measurement_lock_end(token, false, true); /* Earlier generation cannot write or drain. */
    concurrency_measurement_close();
    assert(!concurrency_measurement_snapshot());
    concurrency_measurement_lock_end(current, true, true);
    assert(concurrency_measurement_snapshot()->cpu[0].try_successes == 1);
    assert(!concurrency_measurement_snapshot()->cpu[0].blocking_completions);
    assert(concurrency_measurement_release());
    irq_restore(f);
    assert(concurrency_measurement_prepare(&identity, &initial_wait, 1));
    assert(concurrency_measurement_abort_prepared());
    assert(!concurrency_measurement_abort_prepared());
}
static void invalid_samples(void)
{
    start();
    assert(!concurrency_measurement_lock_begin(&selected, false)); /* IF must be clear. */
    irq_flags_t f = irq_save();
    concurrency_measurement_event(CONCURRENCY_WAKE, 12, 7, 2, 1, 0, 0);
    concurrency_measurement_event(CONCURRENCY_WAKE, 11, 8, 2, 1, 0, 0);
    concurrency_measurement_event(CONCURRENCY_WAKE, 11, 7, 1, 1, 0, 0);
    clock_valid = false;
    concurrency_measurement_event(CONCURRENCY_WAKE, 11, 7, 2, 1, 0, 0);
    clock_valid = true;
    uint64_t t = concurrency_measurement_tick_begin(0);
    concurrency_interval_t v = concurrency_measurement_account_begin(t);
    synthetic_ns = 0;
    concurrency_measurement_account_end(v);
    concurrency_measurement_tick_complete(t);
    ++epoch;
    concurrency_measurement_event(CONCURRENCY_RESUME, 11, 7, 2, 1, 0, 0);
    --epoch;
    irq_restore(f);
    const concurrency_snapshot_t *s = finish();
    assert(s->events == 2 && !s->event[0].valid && !s->event[1].valid && s->invalid == 1);
    assert(!s->cpu[0].account[0].valid);
    assert(concurrency_measurement_release());
    start();
    f = irq_save();
    for (unsigned i = 0; i <= CONCURRENCY_EVENT_CAPACITY; ++i)
        concurrency_measurement_event(CONCURRENCY_HANDOFF, 11, 7, 2, 1, 0, 0);
    irq_restore(f);
    s = finish();
    assert(s->events == CONCURRENCY_EVENT_CAPACITY + 1 && s->dropped == 1);
    assert(concurrency_measurement_release());
}

static pvclock_reference_t reference_point(uint64_t ns)
{
    return (pvclock_reference_t){
        .before={.tsc=ns-100,.ns=ns-100,.version=2,.multiplier=0x80000000,
                 .shift=1,.flags=PVCLOCK_FLAG_STABLE},
        .after={.tsc=ns+100,.ns=ns+100,.version=2,.multiplier=0x80000000,
                .shift=1,.flags=PVCLOCK_FLAG_STABLE},
        .ticks=ns/10,.ns=ns,.period_fs=10000000,.mode=1,.valid=true};
}

static void reference_boundaries(void)
{
    pvclock_reference_t previous=reference_point(1000000),current=reference_point(1001000000);
    start();
    irq_flags_t f=irq_save();
    uint64_t old=concurrency_measurement_reference_begin(0);
    assert(old);
    concurrency_measurement_close();
    assert(!concurrency_measurement_reference_begin(0));
    assert(!concurrency_measurement_snapshot() && !concurrency_measurement_release());
    assert(!concurrency_measurement_prepare(&identity,&initial_wait,1));
    concurrency_measurement_reference_record(old,1,PVCLOCK_REFERENCE_ACCEPTED,&previous,&current);
    assert(!concurrency_measurement_snapshot());
    concurrency_measurement_reference_end(old);
    const concurrency_snapshot_t *s=concurrency_measurement_snapshot();
    assert(s && s->references==1 && s->reference[0].current.ns==current.ns);
    current.ns=1;assert(s->reference[0].current.ns==1001000000);
    assert(concurrency_measurement_release());
    irq_restore(f);

    start();f=irq_save();
    uint64_t token=concurrency_measurement_reference_begin(0);
    concurrency_measurement_reference_record(old,1,PVCLOCK_REFERENCE_ACCEPTED,&previous,&current);
    concurrency_measurement_reference_end(old);
    concurrency_measurement_reference_record(token,0,PVCLOCK_REFERENCE_ACCEPTED,&previous,&current);
    concurrency_measurement_reference_record(token,5,PVCLOCK_REFERENCE_ACCEPTED,&previous,&current);
    concurrency_measurement_reference_record(token,1,0,&previous,&current);
    concurrency_measurement_reference_record(token,1,PVCLOCK_REFERENCE_ACCEPTED,NULL,&current);
    concurrency_measurement_close();assert(!concurrency_measurement_snapshot());
    concurrency_measurement_reference_end(token);s=concurrency_measurement_snapshot();
    assert(s && s->references==0 && s->invalid==4);
    assert(concurrency_measurement_release());irq_restore(f);

    start();f=irq_save();token=concurrency_measurement_reference_begin(0);
    for(unsigned i=0;i<=CONCURRENCY_REFERENCE_CAPACITY;++i)
        concurrency_measurement_reference_record(token,1,PVCLOCK_REFERENCE_ACCEPTED,&previous,&current);
    concurrency_measurement_reference_end(token);irq_restore(f);s=finish();
    assert(s->references==CONCURRENCY_REFERENCE_CAPACITY+1 && s->dropped==1);
    assert(concurrency_measurement_release());
}

/* Exercise the actual serial producer without linking unused kernel services. */
static char output[262144];
static size_t used, emissions;
void serial_write_all(const char *text)
{
    size_t n = strlen(text);
    assert(n >= 2 && text[0] == '\n' && text[n-1] == '\n');
    assert(used + n < sizeof(output));
    memcpy(output+used, text, n+1); used += n; ++emissions;
}
#include "../kernel/src/shell/commands/cmd_concurrency.c"
static void packed_roundtrip(void)
{
    concurrency_account_t samples[16];
    char packed[896];
    for (unsigned i = 0; i < 16; ++i) {
        samples[i] = (concurrency_account_t){
            .before_ns=UINT64_MAX-i*1234567u, .after_ns=i*987654321u,
            .empty_after_ns=UINT64_MAX-i*7654321u, .valid=i&1u};
    }
    assert(pack_accounts(packed,sizeof(packed),samples,16));
    char *cursor=packed;
    uint64_t previous=samples[0].before_ns;
    for (unsigned i=0;i<16;++i) {
        uint64_t value[4];
        for (unsigned j=0;j<4;++j) {
            char *end;
            value[j]=strtoull(cursor,&end,16);
            assert(end!=cursor);
            assert(*end==(j!=3?',':i!=15?';':0));
            cursor=end+(*end!=0);
        }
        uint64_t before=previous+value[0],after=before+value[1];
        assert(before==samples[i].before_ns && after==samples[i].after_ns);
        assert(after+value[2]==samples[i].empty_after_ns && value[3]==samples[i].valid);
        previous=before;
    }
    assert(!*cursor);
    assert(!pack_accounts(packed,8,samples,16));
    assert(!pack_accounts(packed,sizeof(packed),samples,17));
    assert(!pack_accounts(packed,sizeof(packed),samples,0));
    samples[0].valid=2;
    assert(!pack_accounts(packed,sizeof(packed),samples,1));
}
static void producer(void)
{
    start();
    irq_flags_t f = irq_save();
    concurrency_measurement_event(CONCURRENCY_WAKE, 11, 7, 2, 1, 0, 0);
    concurrency_measurement_event(CONCURRENCY_HANDOFF, 11, 7, 2, 1, 0, 0);
    concurrency_measurement_event(CONCURRENCY_RESUME, 11, 7, 2, 1, 0, 0);
    for (unsigned i=0;i<16;++i) {
        uint64_t tick=concurrency_measurement_tick_begin(slot);
        concurrency_measurement_account_end(concurrency_measurement_account_begin(tick));
        concurrency_measurement_tick_complete(tick);
    }
    pvclock_reference_t previous=reference_point(1000000),uncertain=reference_point(1001000000);
    uncertain.after.ns+=20000000;uncertain.after.tsc+=20000000;
    pvclock_reference_t current=reference_point(1031000000);
    uint64_t reference=concurrency_measurement_reference_begin(0);
    concurrency_measurement_reference_record(reference,1,PVCLOCK_REFERENCE_UNCERTAIN,&previous,&uncertain);
    concurrency_measurement_reference_record(reference,2,PVCLOCK_REFERENCE_ACCEPTED,&previous,&current);
    concurrency_measurement_reference_end(reference);
    irq_restore(f);
    (void)finish();
    assert(export_measurement());
    assert(!g_record_errors && emissions == 1 + g_cpu_count + 3 + 1 + 6);
    assert(strstr(output, "[CONCURRENCY][SESSION] schema=5"));
    assert(strstr(output, "[CONCURRENCY][PACKED] cpu=0 first=0 count=16"));
    assert(strstr(output, "[CONCURRENCY][EVENT] sequence=2 kind=3"));
    assert(strstr(output, "[CONCURRENCY][REFERENCE] sequence=1 cpu=0 attempt=2 outcome=1"));
    assert(strstr(output, "[CONCURRENCY][REFERENCEPOINT] sequence=1 side=1 tsc0=1030999900"));
    size_t prior = used;
    char oversized[1025]; memset(oversized, 'x', sizeof(oversized)-1); oversized[1024] = 0;
    record("%s", oversized);
    assert(g_record_errors == 1 && used == prior);
    assert(concurrency_measurement_release());
    assert(fwrite(output,1,used,stdout)==used);
    printf("{\"producer_records\":%zu,\"producer_bytes\":%zu,\"truncation_rejected\":true}\n", emissions, used);
}
int main(void)
{
    concurrency(); boundaries(); invalid_samples(); reference_boundaries(); packed_roundtrip(); producer();
    puts("{\"schema\":1,\"status\":\"PASS\",\"actual_C_recorder\":true,\"actual_ticket_lock\":true,\"threads\":4,\"blocking_acquisitions\":8000,\"try_failures\":8000,\"tick_reconciliation\":true,\"late_generation_rejected\":true,\"active_reset_rejected\":true,\"clock_faults_preserved\":true,\"overflow_preserved\":true}");
}
