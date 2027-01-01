#ifndef HOBBYOS_SERIAL_CONSOLE_H
#define HOBBYOS_SERIAL_CONSOLE_H
#ifdef HOBBYOS_SERIAL_PLATFORM_CONTROL
#if !defined(HOBBYOS_SERIAL_CONSOLE) || !defined(HOBBYOS_SELFTEST) || \
    defined(HOBBYOS_SERIAL_PROOF_CONTROL) || defined(HOBBYOS_SERIAL_PROOF_DIAGNOSTIC) || \
    defined(HOBBYOS_SERIAL_WORKLOAD_CONTROL) || defined(HOBBYOS_MEASUREMENT_PLAN) || \
    defined(HOBBYOS_SELFTEST_AUTORUN) || defined(HOBBYOS_INPUT_TIMING) || \
    defined(HOBBYOS_BACKGROUND_PROBE) || HOBBYOS_IRQ_LATENCY || \
    (defined(HOBBYOS_CONCURRENCY_MEASURE) && HOBBYOS_CONCURRENCY_MEASURE)
#error Platform control requires an exclusive serial SELFTEST image
#endif
#endif
#ifdef HOBBYOS_SERIAL_CONSOLE
#include <stdbool.h>
#include <stdint.h>
#if defined(HOBBYOS_SERIAL_PLATFORM_CONTROL) && !defined(HOBBYOS_SCALING_PROBE)
void serial_console_live_ready(void);
bool serial_console_churn_requested(void);
#endif
#if !defined(HOBBYOS_SELFTEST) || (defined(HOBBYOS_SERIAL_PROOF_DIAGNOSTIC) && !defined(HOBBYOS_SERIAL_PROOF_CONTROL))
#error Serial console requires the exclusive SELFTEST profile
#endif
#ifdef HOBBYOS_SERIAL_PROOF_CONTROL
#if !defined(HOBBYOS_SERIAL_PROOF_DIAGNOSTIC)
#error Proof control requires the diagnostic profile
#endif
/* Shell-owned interval, entered only after the receiver is physically blocked. */
bool serial_console_proof_context(void);
#endif
void serial_console_boot_init(void);
void serial_console_boot_complete(void);
bool serial_console_start(void);
const char *serial_console_rx_status(void);
void serial_console_notify(void);
void serial_console_wait(void);
void serial_console_service(void);
void serial_console_capture(const char *text, unsigned length, bool log);
bool shell_serial_busy(void);
bool shell_serial_reserve(void);
int shell_serial_dispatch(const char *command);
void shell_serial_release(void);
#endif
#endif
