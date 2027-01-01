#ifndef HOBBYOS_SERIAL_PLATFORM_POLICY_H
#define HOBBYOS_SERIAL_PLATFORM_POLICY_H

#include "serial_console.h"
#include "../libc/string.h"

/* The wire grammar is narrower than the local shell. Inspect the original
 * ASCII payload before the shell can normalize whitespace or parse aliases. */
typedef enum {
    PLATFORM_DENY, PLATFORM_QUERY, PLATFORM_LIVE, PLATFORM_CHURN_START,
    PLATFORM_CHURN_WAIT, PLATFORM_CHURN_STOP, PLATFORM_MIGRATE, PLATFORM_RESTART
} platform_operation_t;

#ifdef HOBBYOS_SCALING_PROBE
#define PLATFORM_PROFILE "migration"
static bool platform_cpu(const char **cursor, unsigned *slot)
{
    const char *s = *cursor;
    if (*s < '0' || *s > '9') return false;
    unsigned value = (unsigned)(*s++ - '0');
    if (*s >= '0' && *s <= '9') {
        if (!value) return false;
        value = value * 10 + (unsigned)(*s++ - '0');
    }
    if (value >= 24) return false;
    *cursor = s;
    *slot = value;
    return true;
}
#else
#define PLATFORM_PROFILE "laboratory"
#endif

static platform_operation_t platform_operation(const char *line)
{
    static const char *const queries[] = {
        "cpu", "pci", "diag", "usbdiag", "mem", "taskdiag input"
    };
    for (unsigned i = 0; i < sizeof(queries)/sizeof(queries[0]); ++i)
        if (!strcmp(line, queries[i])) return PLATFORM_QUERY;
    if (!strcmp(line, "restart")) return PLATFORM_RESTART;
#ifdef HOBBYOS_SCALING_PROBE
    static const char prefix[] = "taskmantest migration ";
    if (!strncmp(line, prefix, sizeof(prefix)-1)) {
        const char *p = line + sizeof(prefix)-1;
        unsigned a, b;
        if (platform_cpu(&p, &a) && *p == ' ') {
            ++p;
            if (platform_cpu(&p, &b) && !*p && a != b) return PLATFORM_MIGRATE;
        }
    }
#else
    if (!strcmp(line, "taskmantest live load")) return PLATFORM_LIVE;
    if (!strcmp(line, "taskmantest churn-start 512")) return PLATFORM_CHURN_START;
    if (!strcmp(line, "taskmantest churn-status wait")) return PLATFORM_CHURN_WAIT;
    if (!strcmp(line, "taskmantest churn-stop")) return PLATFORM_CHURN_STOP;
#endif
    return PLATFORM_DENY;
}
#endif
