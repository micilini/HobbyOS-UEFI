#ifndef HOBBYOS_CMD_LOCKDIAG_H
#define HOBBYOS_CMD_LOCKDIAG_H
#include <stdint.h>
void lockdiag_irq_probe(uint8_t vector);
int cmd_lockdiag(int argc, char **argv);
#endif
