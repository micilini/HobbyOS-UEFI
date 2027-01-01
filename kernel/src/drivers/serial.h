#pragma once
#include <stdint.h>
#include "../../../shared/protocol.h"

/* BSP only, before concurrent writers. Pass the adapted handoff or NULL on
 * adaptation failure. Repeated calls preserve the UARTs and their owners. */
void serial_init_from_bootinfo(const BootInfo *boot_info);
void serial_report_active(void);

#ifdef HOBBYOS_SERIAL_CONSOLE
#include <stdbool.h>
#define SERIAL_RX_BATCH 16u
typedef struct { uint8_t byte, errors; } serial_sample_t;
uint16_t serial_console_select(uint16_t requested);
int serial_console_read(serial_sample_t samples[SERIAL_RX_BATCH]);
#define SERIAL_RECORD_LIMIT 384u
typedef enum {
    SERIAL_TX_OK, SERIAL_TX_INVALID, SERIAL_TX_ABSENT, SERIAL_TX_TIMEOUT,
    SERIAL_TX_PANIC, SERIAL_TX_LOG_OVERFLOW, SERIAL_TX_QUARANTINE
} serial_tx_result_t;
serial_tx_result_t serial_console_transmit(const char *data, unsigned size);
#if defined(HOBBYOS_SERIAL_PLATFORM_CONTROL) && !defined(HOBBYOS_SCALING_PROBE)
/* Called by the sole churn controller, outside scheduler and UART locks. */
bool serial_churn_begin(void);
bool serial_churn_batch(unsigned workers, uint64_t retirement_deadline_ns);
bool serial_churn_end(void);
#endif
#endif

void serial_putc_all(char c);
void serial_write_all(const char *s);
/* Terminal owner only, interrupts disabled and all peers parked. */
void serial_terminal_write(const char *text);
void serial_write_hex64_all(uint64_t v);

#ifdef HOBBYOS_SELFTEST
#include <stdbool.h>
/* Explicit diagnostic scope. Copy ordinary fanout bytes until the same task
 * closes the scope, then export them with a byte count and CRC. Panic bypasses
 * the buffer. Any overflow, port error or competing framed TX rejects close. */
bool serial_test_defer_begin(uint64_t *session);
bool serial_test_defer_end(uint64_t session);
#endif

#if defined(HOBBYOS_MEASUREMENT_PLAN) || defined(HOBBYOS_SERIAL_WORKLOAD_CONTROL)
#include <stdbool.h>
bool serial_measurement_begin(const char *line);
bool serial_measurement_end(const char *prefix);
#endif

#ifdef HOBBYOS_SERIAL_WORKLOAD_CONTROL
/* The shell is the only reader. No polling or RX task runs inside a handler. */
uint16_t serial_workload_select(uint16_t requested);
int serial_workload_read(uint8_t *byte);
#ifdef HOBBYOS_SERIAL_WORKLOAD_REBOOT
/* One bounded observation of the selected UART's physical TX drain. */
int serial_workload_tx_idle(void);
#endif
#endif

#if defined(HOBBYOS_SERIAL_PROOF_DIAGNOSTIC) && HOBBYOS_SERIAL_PROOF_DIAGNOSTIC
#include <stdbool.h>
#include <stddef.h>
/* Test-only exclusive export. Normal diagnostics are retained until close;
 * panic output always bypasses this ownership and invalidates the export. */
bool serial_proof_begin(uint64_t session);
bool serial_proof_write(uint64_t session, const void *bytes, size_t length);
/* At a complete proof-record boundary, export pending ordinary bytes in
 * length/digest-bound auxiliary frames without releasing UART ownership. */
bool serial_proof_flush(uint64_t session);
bool serial_proof_end(uint64_t session);
bool serial_proof_record(const void *bytes, size_t length);
void serial_proof_aux_totals(uint64_t *records, uint64_t *bytes);
uint32_t serial_proof_failure_mask(void);
#endif
