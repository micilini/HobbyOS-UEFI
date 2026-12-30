/* Give the worker private clock and identity state. The controller's reader
 * still uses the actual IRQ probe with its original hosted interrupt seam. */
#define main calibration_checks
#define irq_is_enabled writer_enabled
#define irq_latency_host_read_tsc writer_tsc
#define irq_latency_identity_sample writer_sample
#define irq_latency_identity_prepare writer_ready
#define cpu_get_cpuid_count writer_cpuid
#define hpet_read_counter_sample simulated_sample
#include "irq-latency-calibration-host.c"
#undef main
#undef hpet_read_counter_sample
#undef irq_latency_identity_sample
#define irq_latency_identity_sample current_writer

extern void sibling_handshake(void);
extern bool sibling_writer_pinned(void);
void *sibling_writer(void *argument);

static bool current_writer(uint32_t *cpu, uint64_t *sw)
{
    *cpu = 23;
    *sw = sequence;
    return true;
}

static bool hpet_read_counter_sample(hpet_counter_sample_t *out)
{
    assert(sibling_writer_pinned());
    sibling_handshake();
    bool ok = simulated_sample(out);
    sibling_handshake();
    return ok;
}

#include "../kernel/src/core/irq_latency_calibration.c"

void *sibling_writer(void *argument)
{
    (void)argument;
    irq_latency_calibration_window_t w;
    increment = 50000;
    assert(irq_latency_reference_acquire(&w) == 1);
    assert(reads == 6 && timestamps == 4 && w.polls == 4 && w.pause_batches == 3);
    assert(w.begin.valid && w.end.valid && w.begin.cpu == 23 && w.end.cpu == 23);
    assert(w.end.ticks - w.begin.ticks == 250000 && !sibling_writer_pinned());
    return NULL;
}
