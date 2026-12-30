#ifndef HOBBYOS_SERIAL_CONSOLE_H
#define HOBBYOS_SERIAL_CONSOLE_H
#ifdef HOBBYOS_SERIAL_CONSOLE
#include <stdbool.h>
#include <stdint.h>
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
