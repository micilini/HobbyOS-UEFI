#ifndef HOBBYOS_DIAGNOSTICS_H
#define HOBBYOS_DIAGNOSTICS_H

#include <stdbool.h>

/* The post-bootstrap observer is never a panic handler. */
void diagnostics_boot_publish(bool runtime_ready, bool text_display);
int cmd_diag(int argc, char **argv);

#endif
