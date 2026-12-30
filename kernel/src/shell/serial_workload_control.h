#pragma once
#ifdef HOBBYOS_SERIAL_WORKLOAD_CONTROL
void serial_workload_control_init(void);
void serial_workload_control_release(void);
void serial_workload_control_run(void);
#ifdef HOBBYOS_SERIAL_WORKLOAD_REBOOT
void serial_workload_control_poll_restart(void);
#endif
#endif
