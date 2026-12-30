#ifndef HOBBYOS_CPU_LIMITS_H
#define HOBBYOS_CPU_LIMITS_H

/* Upper bound for dense logical slots. Firmware APIC IDs are not indices. */
#ifndef HOBBYOS_MAX_CPUS
#define HOBBYOS_MAX_CPUS 2048u
#endif
#if HOBBYOS_MAX_CPUS < 32 || HOBBYOS_MAX_CPUS > 2048
#error "Configure 32..2048 possible slots. The running system can have one CPU."
#endif

#endif
