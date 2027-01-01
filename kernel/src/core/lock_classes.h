#ifndef HOBBYOS_LOCK_CLASSES_H
#define HOBBYOS_LOCK_CLASSES_H
/* Stable logical contracts; object addresses identify instances, never classes. */
#define LOCK_CLASS_TABLE(X) \
 X(UNCLASSIFIED, "unclassified") \
 X(SCHEDULER, "scheduler") \
 X(SEMAPHORE, "semaphore-queue") \
 X(INPUT_QUEUE, "input-queue") \
 X(INPUT_ROUTER, "input-router") \
 X(MODAL_SESSION, "modal-session") \
 X(MODAL_UI, "modal-ui") \
 X(TIMERS, "timers") \
 X(TASK_LIFECYCLE, "task-lifecycle") \
 X(DPC, "deferred-calls") \
 X(IRQ_READY, "irq-readiness") \
 X(CLOCK_EVENT, "clock-event") \
 X(HPET, "hpet-control") \
 X(PMM, "physical-allocator") \
 X(HEAP, "heap") \
 X(PAGING, "page-tables") \
 X(STACKS, "stack-registry") \
 X(MAPPINGS, "owned-mappings") \
 X(DMA, "dma-registry") \
 X(ACPI, "acpi-views") \
 X(CONSOLE, "console") \
 X(SERIAL, "serial") \
 X(SHELL, "shell") \
 X(USB_HUB, "usb-hub") \
 X(USB_HOTPLUG, "usb-hotplug") \
 X(XHCI_EP0, "xhci-endpoint-zero") \
 X(XHCI_EVENT, "xhci-event-ring") \
 X(IOAPIC, "ioapic-controller") \
 X(TASKMAN_STATS, "taskman-statistics") \
 X(SEM_OBSERVER, "semaphore-observer") \
 X(LOCK_TEST, "ticket-workload") \
 X(LOCAL_OUTER, "cpu-local-outer") \
 X(LOCAL_INNER, "cpu-local-inner") \
 X(LOCAL_CONTENTION, "cpu-local-contention") \
 X(TLB_TRACE, "tlb-test-trace") \
 X(FIXTURE_FIRST, "validator-first") \
 X(FIXTURE_SECOND, "validator-second") \
 X(FIXTURE_THIRD, "validator-third") \
 X(FIXTURE_INSTANCES, "validator-instances") \
 X(TASK_REGISTRY, "task-registry") \
 X(TASK_STATE, "task-state") \
 X(RUNQUEUE, "cpu-runqueue") \
 X(RCU, "rcu") \
 X(KEYBOARD_STATE, "keyboard-state")
#define LOCK_CLASS_ENUM(symbol, name) LOCK_CLASS_##symbol,
typedef enum { LOCK_CLASS_TABLE(LOCK_CLASS_ENUM) LOCK_CLASS_COUNT } lock_class_t;
#undef LOCK_CLASS_ENUM
#endif
