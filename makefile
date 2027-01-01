.PHONY: all clean image production-image production-test-policy kernel-check deps-check deps-check-kernel deps-check-image deps-check-qemu run qemu-agent-start qemu-agent-status qemu-agent-monitor qemu-agent-type qemu-agent-key qemu-agent-logs qemu-agent-stop qemu-agent-wait test-clock-matrix test-taskman-visual test-interrupt-bringup test-timer-clockevent selftest-kernel stack-check

.DEFAULT_GOAL := all

# Makefile HobbyOS - Modular & Fixed

ARCH ?= x86_64

# Pastas
BOOT_DIR = bootloader
KERNEL_DIR = kernel

# Ferramentas
CC = gcc
LD = ld
OBJCOPY = objcopy

# --- CONFIGURAÇÃO CRÍTICA DO GNU-EFI ---
# Ajuste estes caminhos conforme a instalação local do GNU-EFI.
MULTIARCH := $(shell $(CC) -print-multiarch 2>/dev/null)
EFI_LIB_CANDIDATES := /usr/lib /usr/lib64 /usr/lib/$(MULTIARCH) /usr/lib/gnuefi /usr/local/lib
EFILIB ?= $(firstword $(foreach d,$(EFI_LIB_CANDIDATES),$(if $(wildcard $(d)/crt0-efi-$(ARCH).o),$(d))))
EFIINC ?= $(firstword $(wildcard /usr/include/efi /usr/local/include/efi))

# O arquivo mágico (CRT0) e o Script de Linkagem
CRT0 = $(EFILIB)/crt0-efi-$(ARCH).o
LDSCRIPT = $(EFILIB)/elf_$(ARCH)_efi.lds

# Flags Bootloader
EFIINCS = -I$(EFIINC) -I$(EFIINC)/$(ARCH) -I$(EFIINC)/protocol
CFLAGS_EFI = $(EFIINCS) -std=gnu11 -MMD -MP -fno-stack-protector -fpic -fshort-wchar -mno-red-zone -DEFI_FUNCTION_WRAPPER -Wall
BOOT_MENU ?= 0
ifeq ($(BOOT_MENU),1)
CFLAGS_EFI += -DHOBBYOS_BOOT_MENU=1
else ifneq ($(BOOT_MENU),0)
$(error BOOT_MENU must be 0 or 1)
endif
# Note que removemos o script do LDFLAGS aqui para colocar na regra de compilação explicitamente
LDFLAGS_EFI = -nostdlib -znocombreloc -shared -Bsymbolic -L $(EFILIB) -L /usr/lib -lgnuefi -lefi

# Flags Kernel
KERNEL_COMMON_FLAGS = -ffreestanding -mno-red-zone -mgeneral-regs-only -mcmodel=kernel -fno-pic -fno-pie
KERNEL_C_POLICY_FLAGS = -O2 -fno-strict-aliasing -fno-stack-protector -fno-delete-null-pointer-checks -fno-omit-frame-pointer
KERNEL_WARNING_FLAGS = -Wall -Wextra -Wundef -Wmissing-prototypes -Wvla -Wframe-larger-than=2048 -Werror
KERNEL_EXTRA_CFLAGS ?=
SELFTEST ?= 0
SELFTEST_AUTORUN ?= 0
TSC_CLOCK_TEST ?= 0
ifneq ($(filter $(TSC_CLOCK_TEST),0 1 2),$(TSC_CLOCK_TEST))
$(error TSC_CLOCK_TEST must be 0, 1 or 2)
endif
ifneq ($(TSC_CLOCK_TEST),0)
ifneq ($(SELFTEST),1)
$(error TSC_CLOCK_TEST requires SELFTEST=1)
endif
endif
CONCURRENCY_MEASURE ?= 0
CONCURRENCY_WAKE_BATCHES ?= 1
ifeq ($(CONCURRENCY_WAKE_BATCHES),32)
ifneq ($(SELFTEST),1)
$(error CONCURRENCY_WAKE_BATCHES=32 requires SELFTEST=1)
endif
else ifneq ($(CONCURRENCY_WAKE_BATCHES),1)
$(error CONCURRENCY_WAKE_BATCHES must be 1 or 32)
endif
CONCURRENCY_MEASUREMENT_SRCS =
ifeq ($(CONCURRENCY_MEASURE),1)
ifneq ($(SELFTEST),1)
$(error CONCURRENCY_MEASURE=1 requires SELFTEST=1)
endif
CONCURRENCY_MEASUREMENT_SRCS += $(KERNEL_DIR)/src/core/concurrency_measurement.c
else ifneq ($(CONCURRENCY_MEASURE),0)
$(error CONCURRENCY_MEASURE must be 0 or 1)
endif
SERIAL_PROOF_DIAGNOSTIC ?= 0
SERIAL_PROOF_ID ?= 0
SERIAL_CONSOLE ?= 0
SERIAL_CONSOLE_IO ?= 0
SERIAL_PLATFORM_CONTROL ?= 0
SERIAL_PROOF_CONTROL ?= 0
ifeq ($(SERIAL_PROOF_CONTROL),1)
ifneq ($(SELFTEST)$(SERIAL_CONSOLE)$(SERIAL_PROOF_DIAGNOSTIC),111)
$(error SERIAL_PROOF_CONTROL=1 requires SELFTEST=1 SERIAL_CONSOLE=1 SERIAL_PROOF_DIAGNOSTIC=1)
endif
else ifneq ($(SERIAL_PROOF_CONTROL),0)
$(error SERIAL_PROOF_CONTROL must be 0 or 1)
endif
ifeq ($(SERIAL_CONSOLE),1)
ifneq ($(SELFTEST),1)
$(error SERIAL_CONSOLE=1 requires SELFTEST=1)
endif
ifneq ($(SERIAL_PROOF_DIAGNOSTIC),$(SERIAL_PROOF_CONTROL))
$(error Combining serial console and proof requires SERIAL_PROOF_CONTROL=1)
endif
SERIAL_CONSOLE_SRCS = $(KERNEL_DIR)/src/shell/serial_console.c
else ifneq ($(SERIAL_CONSOLE),0)
$(error SERIAL_CONSOLE must be 0 or 1)
endif
ifeq ($(SERIAL_PROOF_DIAGNOSTIC),1)
ifneq ($(SELFTEST)$(IRQ_LATENCY),11)
$(error SERIAL_PROOF_DIAGNOSTIC=1 requires SELFTEST=1 IRQ_LATENCY=1)
endif
else ifneq ($(SERIAL_PROOF_DIAGNOSTIC),0)
$(error SERIAL_PROOF_DIAGNOSTIC must be 0 or 1)
endif
FORMAT_TEST ?= 0
DEBUG_ASSERT ?= 1
LOCK_VALIDATOR ?= $(DEBUG_ASSERT)
LOCK_VALIDATOR_SRCS =
ifeq ($(LOCK_VALIDATOR),1)
ifneq ($(DEBUG_ASSERT),1)
$(error LOCK_VALIDATOR=1 requires DEBUG_ASSERT=1)
endif
LOCK_VALIDATOR_SRCS += $(KERNEL_DIR)/src/core/lock_graph.c $(KERNEL_DIR)/src/core/lock_validator.c
else ifneq ($(LOCK_VALIDATOR),0)
$(error LOCK_VALIDATOR must be 0 or 1)
endif
IRQ_LATENCY ?= 0
IRQ_ENTRY_DIAGNOSTIC ?= 0
IRQ_LATENCY_DETAILS ?= 1
IRQ_LOCAL_TSC_ORDER ?= 0
IRQ_SMT_DIAGNOSTIC ?= 0
IRQ_SMT_GUARD ?= 0
ifeq ($(IRQ_SMT_GUARD),1)
ifneq ($(IRQ_SMT_DIAGNOSTIC),1)
$(error IRQ_SMT_GUARD=1 requires IRQ_SMT_DIAGNOSTIC=1)
endif
else ifneq ($(IRQ_SMT_GUARD),0)
$(error IRQ_SMT_GUARD must be 0 or 1)
endif
ifeq ($(IRQ_SMT_DIAGNOSTIC),1)
ifneq ($(SERIAL_PROOF_DIAGNOSTIC)$(IRQ_ENTRY_DIAGNOSTIC)$(IRQ_LOCAL_TSC_ORDER),111)
$(error IRQ_SMT_DIAGNOSTIC=1 requires SERIAL_PROOF_DIAGNOSTIC=1 IRQ_ENTRY_DIAGNOSTIC=1 IRQ_LOCAL_TSC_ORDER=1)
endif
else ifneq ($(IRQ_SMT_DIAGNOSTIC),0)
$(error IRQ_SMT_DIAGNOSTIC must be 0 or 1)
endif
ifeq ($(IRQ_LOCAL_TSC_ORDER),1)
ifneq ($(IRQ_LATENCY)$(SELFTEST),11)
$(error IRQ_LOCAL_TSC_ORDER=1 requires IRQ_LATENCY=1 SELFTEST=1)
endif
else ifneq ($(IRQ_LOCAL_TSC_ORDER),0)
$(error IRQ_LOCAL_TSC_ORDER must be 0 or 1)
endif
ifeq ($(IRQ_LATENCY_DETAILS),0)
ifneq ($(IRQ_ENTRY_DIAGNOSTIC),1)
$(error IRQ_LATENCY_DETAILS=0 requires IRQ_ENTRY_DIAGNOSTIC=1)
endif
else ifneq ($(IRQ_LATENCY_DETAILS),1)
$(error IRQ_LATENCY_DETAILS must be 0 or 1)
endif
ifeq ($(IRQ_ENTRY_DIAGNOSTIC),1)
ifneq ($(IRQ_LATENCY)$(SELFTEST),11)
$(error IRQ_ENTRY_DIAGNOSTIC=1 requires IRQ_LATENCY=1 SELFTEST=1)
endif
else ifneq ($(IRQ_ENTRY_DIAGNOSTIC),0)
$(error IRQ_ENTRY_DIAGNOSTIC must be 0 or 1)
endif
IRQ_LATENCY_SRCS =
ifeq ($(IRQ_LATENCY),1)
ifneq ($(DEBUG_ASSERT),1)
$(error IRQ_LATENCY=1 requires DEBUG_ASSERT=1)
endif
ifeq ($(IRQ_SMT_DIAGNOSTIC),1)
IRQ_LATENCY_SRCS += $(KERNEL_DIR)/src/core/irq_latency_sibling.c
endif
IRQ_LATENCY_SRCS += $(KERNEL_DIR)/src/core/irq_latency_interior.c
ifeq ($(IRQ_ENTRY_DIAGNOSTIC),1)
IRQ_LATENCY_SRCS += $(KERNEL_DIR)/src/core/irq_latency_heap.c
endif
IRQ_LATENCY_SRCS += $(KERNEL_DIR)/src/core/irq_latency_time.c $(KERNEL_DIR)/src/core/irq_latency_pairs.c
IRQ_LATENCY_SRCS += $(KERNEL_DIR)/src/core/irq_latency_record.c
IRQ_LATENCY_SRCS += $(KERNEL_DIR)/src/core/irq_latency_component.c
IRQ_LATENCY_SRCS += $(KERNEL_DIR)/src/core/irq_latency_scope.c
IRQ_LATENCY_SRCS += $(KERNEL_DIR)/src/core/irq_latency_boundary.c \
                    $(KERNEL_DIR)/src/core/irq_latency_calibration.c \
                    $(KERNEL_DIR)/src/core/irq_latency_arch.S
else ifneq ($(IRQ_LATENCY),0)
$(error IRQ_LATENCY must be 0 or 1)
endif
ASSERT_TEST ?= 0
ARCH_TEST ?= 0
ARCH_NEGATIVE_GP ?= 0
ifeq ($(DEBUG_ASSERT),1)
else ifneq ($(DEBUG_ASSERT),0)
$(error DEBUG_ASSERT must be 0 or 1)
endif
ifeq ($(SELFTEST_AUTORUN),1)
ifneq ($(SELFTEST),1)
$(error SELFTEST_AUTORUN=1 requires SELFTEST=1)
endif
endif
ifeq ($(FORMAT_TEST),1)
ifneq ($(SELFTEST),1)
$(error FORMAT_TEST=1 requires SELFTEST=1)
endif
endif
ifeq ($(ASSERT_TEST),1)
ifneq ($(SELFTEST),1)
$(error ASSERT_TEST=1 requires SELFTEST=1)
endif
ifneq ($(DEBUG_ASSERT),1)
$(error ASSERT_TEST=1 requires DEBUG_ASSERT=1)
endif
endif
ifeq ($(ARCH_TEST),1)
ifneq ($(SELFTEST),1)
$(error ARCH_TEST=1 requires SELFTEST=1)
endif
ifneq ($(DEBUG_ASSERT),1)
$(error ARCH_TEST=1 requires DEBUG_ASSERT=1)
endif
else ifneq ($(ARCH_TEST),0)
$(error ARCH_TEST must be 0 or 1)
endif
ifeq ($(ARCH_NEGATIVE_GP),1)
ifneq ($(ARCH_TEST),1)
$(error ARCH_NEGATIVE_GP=1 requires ARCH_TEST=1)
endif
else ifneq ($(ARCH_NEGATIVE_GP),0)
$(error ARCH_NEGATIVE_GP must be 0 or 1)
endif
SELFTEST_CFLAGS =
SCALING_PROBE ?= 0
ifeq ($(SCALING_PROBE),1)
ifneq ($(SELFTEST)$(SELFTEST_AUTORUN)$(LOCK_VALIDATOR)$(IRQ_LATENCY),1010)
$(error SCALING_PROBE requires SELFTEST=1 SELFTEST_AUTORUN=0 LOCK_VALIDATOR=1 IRQ_LATENCY=0)
endif
ifneq ($(filter 1,$(INPUT_TIMING) $(BACKGROUND_PROBE) $(MEASUREMENT_PLAN) $(SERIAL_WORKLOAD_MEASURE)),)
$(error Use separate images for scaling and other measurement profiles)
endif
SELFTEST_CFLAGS += -DHOBBYOS_SCALING_PROBE=1
else ifneq ($(SCALING_PROBE),0)
$(error SCALING_PROBE must be 0 or 1)
endif
BACKGROUND_PROBE ?= 0
INPUT_TIMING ?= 0
ifneq ($(filter-out 0 1,$(BACKGROUND_PROBE) $(INPUT_TIMING)),)
$(error BACKGROUND_PROBE and INPUT_TIMING must be 0 or 1)
endif
ifneq ($(filter 1,$(BACKGROUND_PROBE) $(INPUT_TIMING)),)
ifneq ($(SELFTEST)$(SELFTEST_AUTORUN),10)
$(error Input and background measurements require SELFTEST=1 SELFTEST_AUTORUN=0)
endif
endif
ifeq ($(BACKGROUND_PROBE),1)
SELFTEST_CFLAGS += -DHOBBYOS_BACKGROUND_PROBE=1
endif
ifeq ($(INPUT_TIMING),1)
ifneq ($(LOCK_VALIDATOR)$(IRQ_LATENCY),00)
$(error INPUT_TIMING requires LOCK_VALIDATOR=0 IRQ_LATENCY=0)
endif
SELFTEST_CFLAGS += -DHOBBYOS_INPUT_TIMING=1
endif
MEASUREMENT_PLAN ?= 0
SERIAL_WORKLOAD_CONTROL ?= 0
SERIAL_WORKLOAD_IO ?= 0
SERIAL_WORKLOAD_MEASURE ?= 0
ifeq ($(SERIAL_WORKLOAD_MEASURE),1)
ifneq ($(SERIAL_WORKLOAD_CONTROL),1)
$(error SERIAL_WORKLOAD_MEASURE requires SERIAL_WORKLOAD_CONTROL=1)
endif
SELFTEST_CFLAGS += -DHOBBYOS_SERIAL_WORKLOAD_MEASURE=1
else ifneq ($(SERIAL_WORKLOAD_MEASURE),0)
$(error SERIAL_WORKLOAD_MEASURE must be 0 or 1)
endif
SERIAL_WORKLOAD_REBOOT ?= 0
ifeq ($(SERIAL_WORKLOAD_REBOOT),1)
ifneq ($(SERIAL_WORKLOAD_CONTROL),1)
$(error SERIAL_WORKLOAD_REBOOT requires SERIAL_WORKLOAD_CONTROL=1)
endif
SELFTEST_CFLAGS += -DHOBBYOS_SERIAL_WORKLOAD_REBOOT=1
else ifneq ($(SERIAL_WORKLOAD_REBOOT),0)
$(error SERIAL_WORKLOAD_REBOOT must be 0 or 1)
endif
ifeq ($(SERIAL_WORKLOAD_CONTROL),1)
ifneq ($(SELFTEST)$(DEBUG_ASSERT)$(LOCK_VALIDATOR)$(CONCURRENCY_MEASURE)$(CONCURRENCY_WAKE_BATCHES),111132)
$(error SERIAL_WORKLOAD_CONTROL requires SELFTEST=1 DEBUG_ASSERT=1 LOCK_VALIDATOR=1 CONCURRENCY_MEASURE=1 CONCURRENCY_WAKE_BATCHES=32)
endif
ifneq ($(SERIAL_CONSOLE)$(SERIAL_PROOF_DIAGNOSTIC)$(IRQ_LATENCY)$(MEASUREMENT_PLAN)$(SELFTEST_AUTORUN)$(TSC_CLOCK_TEST)$(ASSERT_TEST)$(FORMAT_TEST)$(ARCH_TEST),000000000)
$(error SERIAL_WORKLOAD_CONTROL requires an exclusive three-workload SELFTEST build)
endif
SELFTEST_CFLAGS += -DHOBBYOS_SERIAL_WORKLOAD_CONTROL=1 -DHOBBYOS_SERIAL_WORKLOAD_IO=$(SERIAL_WORKLOAD_IO)
CONCURRENCY_MEASUREMENT_SRCS += $(KERNEL_DIR)/src/shell/serial_workload_control.c
else ifneq ($(SERIAL_WORKLOAD_CONTROL),0)
$(error SERIAL_WORKLOAD_CONTROL must be 0 or 1)
endif
ifeq ($(MEASUREMENT_PLAN),1)
ifneq ($(SELFTEST)$(DEBUG_ASSERT)$(LOCK_VALIDATOR)$(CONCURRENCY_MEASURE)$(CONCURRENCY_WAKE_BATCHES),11111)
$(error MEASUREMENT_PLAN requires SELFTEST=1 DEBUG_ASSERT=1 LOCK_VALIDATOR=1 CONCURRENCY_MEASURE=1 CONCURRENCY_WAKE_BATCHES=1)
endif
ifneq ($(SERIAL_CONSOLE)$(SERIAL_PROOF_DIAGNOSTIC)$(IRQ_LATENCY)$(SELFTEST_AUTORUN)$(TSC_CLOCK_TEST)$(ASSERT_TEST)$(FORMAT_TEST)$(ARCH_TEST),00000000)
$(error MEASUREMENT_PLAN requires an exclusive TX-only measurement build)
endif
SELFTEST_CFLAGS += -DHOBBYOS_MEASUREMENT_PLAN=1
CONCURRENCY_MEASUREMENT_SRCS += $(KERNEL_DIR)/src/shell/measurement_plan.c
else ifneq ($(MEASUREMENT_PLAN),0)
$(error MEASUREMENT_PLAN must be 0 or 1)
endif
ifeq ($(SERIAL_CONSOLE),1)
SELFTEST_CFLAGS += -DHOBBYOS_SERIAL_CONSOLE=1 -DHOBBYOS_SERIAL_IO=$(SERIAL_CONSOLE_IO)
endif
ifeq ($(SERIAL_PLATFORM_CONTROL),1)
ifneq ($(SELFTEST)$(SERIAL_CONSOLE),11)
$(error SERIAL_PLATFORM_CONTROL requires SELFTEST=1 SERIAL_CONSOLE=1)
endif
ifneq ($(SERIAL_PROOF_CONTROL)$(SERIAL_PROOF_DIAGNOSTIC)$(SERIAL_WORKLOAD_CONTROL)$(IRQ_LATENCY)$(MEASUREMENT_PLAN)$(SELFTEST_AUTORUN)$(TSC_CLOCK_TEST)$(ASSERT_TEST)$(FORMAT_TEST)$(ARCH_TEST)$(INPUT_TIMING)$(BACKGROUND_PROBE)$(CONCURRENCY_MEASURE),0000000000000)
$(error SERIAL_PLATFORM_CONTROL requires an exclusive laboratory or scaling profile)
endif
SELFTEST_CFLAGS += -DHOBBYOS_SERIAL_PLATFORM_CONTROL=1
else ifneq ($(SERIAL_PLATFORM_CONTROL),0)
$(error SERIAL_PLATFORM_CONTROL must be 0 or 1)
endif
ifeq ($(SERIAL_PROOF_CONTROL),1)
SELFTEST_CFLAGS += -DHOBBYOS_SERIAL_PROOF_CONTROL=1
endif
SELFTEST_CFLAGS += -DHOBBYOS_TSC_CLOCK_TEST=$(TSC_CLOCK_TEST)
ifeq ($(CONCURRENCY_WAKE_BATCHES),32)
SELFTEST_CFLAGS += -DHOBBYOS_CONCURRENCY_WAKE_BATCHES=32
endif
ifeq ($(CONCURRENCY_MEASURE),1)
SELFTEST_CFLAGS += -DHOBBYOS_CONCURRENCY_MEASURE=1
endif
ifeq ($(SERIAL_PROOF_DIAGNOSTIC),1)
SELFTEST_CFLAGS += -DHOBBYOS_SERIAL_PROOF_DIAGNOSTIC=1
ifeq ($(IRQ_SMT_DIAGNOSTIC),1)
SELFTEST_CFLAGS += -DHOBBYOS_IRQ_SMT_DIAGNOSTIC=1
ifeq ($(IRQ_SMT_GUARD),1)
SELFTEST_CFLAGS += -DHOBBYOS_IRQ_SMT_GUARD=1
endif
endif
SELFTEST_CFLAGS += -DHOBBYOS_SERIAL_PROOF_ID=$(SERIAL_PROOF_ID)
endif
SELFTEST_CFLAGS += -DHOBBYOS_DEBUG_ASSERT=$(DEBUG_ASSERT)
SELFTEST_CFLAGS += -DHOBBYOS_LOCK_VALIDATOR=$(LOCK_VALIDATOR)
SELFTEST_CFLAGS += -DHOBBYOS_IRQ_LATENCY=$(IRQ_LATENCY)
SELFTEST_CFLAGS += -DHOBBYOS_IRQ_ENTRY_DIAGNOSTIC=$(IRQ_ENTRY_DIAGNOSTIC)
SELFTEST_CFLAGS += -DHOBBYOS_IRQ_LATENCY_DETAILS=$(IRQ_LATENCY_DETAILS)
SELFTEST_CFLAGS += -DHOBBYOS_IRQ_LOCAL_TSC_ORDER=$(IRQ_LOCAL_TSC_ORDER)
ifeq ($(SELFTEST),1)
SELFTEST_CFLAGS += -DHOBBYOS_SELFTEST=1
endif
FRAMEBUFFER_REFERENCE ?= 0
ifeq ($(FRAMEBUFFER_REFERENCE),1)
ifneq ($(SELFTEST),1)
$(error FRAMEBUFFER_REFERENCE=1 requires SELFTEST=1)
endif
SELFTEST_CFLAGS += -DHOBBYOS_FRAMEBUFFER_REFERENCE=1
endif
ifeq ($(SELFTEST_AUTORUN),1)
SELFTEST_CFLAGS += -DHOBBYOS_SELFTEST_AUTORUN=1
endif
FORMAT_TEST_SRCS =
ifeq ($(FORMAT_TEST),1)
SELFTEST_CFLAGS += -DHOBBYOS_FORMAT_TEST=1
FORMAT_TEST_SRCS += $(KERNEL_DIR)/src/libc/format_selftest.c
endif
ASSERT_TEST_SRCS =
ifeq ($(ASSERT_TEST),1)
SELFTEST_CFLAGS += -DHOBBYOS_ASSERT_TEST=1
ASSERT_TEST_SRCS += $(KERNEL_DIR)/src/core/assert_selftest.c
endif
ARCH_TEST_SRCS =
ifeq ($(ARCH_TEST),1)
SELFTEST_CFLAGS += -DHOBBYOS_ARCH_TEST=1
ARCH_TEST_SRCS += $(KERNEL_DIR)/src/cpu/arch_selftest.c
endif
DIAGNOSTIC_COMMAND_SRCS =
ifeq ($(SCALING_PROBE),1)
DIAGNOSTIC_COMMAND_SRCS += $(KERNEL_DIR)/src/shell/commands/scaling_probe.c \
                           $(KERNEL_DIR)/src/shell/commands/numa_probe.c \
                           $(KERNEL_DIR)/src/shell/commands/migration_probe.c
endif
ifeq ($(BACKGROUND_PROBE),1)
DIAGNOSTIC_COMMAND_SRCS += $(KERNEL_DIR)/src/shell/commands/background_probe.c
endif
ifeq ($(INPUT_TIMING),1)
DIAGNOSTIC_COMMAND_SRCS += $(KERNEL_DIR)/src/core/input_timing.c \
                           $(KERNEL_DIR)/src/core/input_intervals.c
endif
ifeq ($(SELFTEST),1)
ifeq ($(LOCK_VALIDATOR),1)
DIAGNOSTIC_COMMAND_SRCS += $(KERNEL_DIR)/src/shell/commands/cmd_lockdiag.c
endif
DIAGNOSTIC_COMMAND_SRCS += $(KERNEL_DIR)/src/core/selftest.c \
                         $(KERNEL_DIR)/src/core/scheduler_registry_test.c \
                         $(KERNEL_DIR)/src/core/scheduler_runqueue_test.c \
                         $(KERNEL_DIR)/src/core/scheduler_wake_test.c \
                         $(KERNEL_DIR)/src/core/remote_wake_test.c \
                         $(KERNEL_DIR)/src/core/rcu_test.c \
                         $(KERNEL_DIR)/src/core/registry_contention_test.c \
                         $(KERNEL_DIR)/src/core/timer_test.c \
                         $(KERNEL_DIR)/src/core/load_balance_test.c \
                         $(KERNEL_DIR)/src/core/reschedule_ipi_test.c \
                         $(KERNEL_DIR)/src/core/scheduler_entry_test.c \
                         $(KERNEL_DIR)/src/core/task_monitor_test.c \
                         $(KERNEL_DIR)/src/shell/commands/cmd_clockdiag.c \
                         $(KERNEL_DIR)/src/shell/commands/cmd_concurrency.c \
                         $(KERNEL_DIR)/src/shell/commands/cmd_panic.c \
                         $(KERNEL_DIR)/src/shell/commands/cmd_irq.c \
                         $(KERNEL_DIR)/src/shell/commands/cmd_usbdiag.c \
                         $(KERNEL_DIR)/src/shell/commands/cmd_smpstress.c \
                         $(KERNEL_DIR)/src/shell/commands/cmd_taskdiag.c \
                         $(KERNEL_DIR)/src/shell/commands/cmd_tasktest.c \
                         $(KERNEL_DIR)/src/shell/commands/cmd_schedtest.c \
                         $(KERNEL_DIR)/src/shell/commands/cmd_synctest.c \
                         $(KERNEL_DIR)/src/shell/commands/cmd_accounttest.c \
                         $(KERNEL_DIR)/src/shell/commands/cmd_killtest.c \
                         $(KERNEL_DIR)/src/shell/commands/cmd_reaptest.c \
                         $(KERNEL_DIR)/src/shell/commands/cmd_inputtest.c \
                         $(KERNEL_DIR)/src/shell/commands/cmd_modaltest.c \
                         $(KERNEL_DIR)/src/shell/commands/cmd_taskmantest.c \
                         $(KERNEL_DIR)/src/shell/commands/taskman_cost.c
endif
LOCK_TEST_SRCS =
ALLOC_TEST_SRCS =
BUILD_PROFILE_TEST_SRCS =
MEMORY_OBSERVATION_SRCS =
ifneq ($(filter 1,$(DEBUG_ASSERT) $(SELFTEST)),)
MEMORY_OBSERVATION_SRCS += $(KERNEL_DIR)/src/memory/page_table_decode.c \
                          $(KERNEL_DIR)/src/cpu/cpu_control_snapshot.c
endif
ifeq ($(SELFTEST),1)
MEMORY_OBSERVATION_SRCS += $(KERNEL_DIR)/src/memory/memory_observe_decode.c \
                          $(KERNEL_DIR)/src/memory/memory_observation.c \
                          $(KERNEL_DIR)/src/shell/commands/cmd_memory_observation.c
MEMORY_OBSERVATION_SRCS += $(KERNEL_DIR)/src/memory/tlb_fixture.c \
                          $(KERNEL_DIR)/src/smp/cpu_request_pair.c \
                          $(KERNEL_DIR)/src/memory/tlb_proof.c \
                          $(KERNEL_DIR)/src/shell/commands/cmd_tlbtest.c
MEMORY_OBSERVATION_SRCS += $(KERNEL_DIR)/src/memory/mapping_probe.c \
                          $(KERNEL_DIR)/src/memory/device_mapping_benchmark.c \
                          $(KERNEL_DIR)/src/memory/mapping_reuse_probe.c \
                          $(KERNEL_DIR)/src/memory/cache_mapping_probe.c \
                          $(KERNEL_DIR)/src/memory/mapping_probe_match.c \
                          $(KERNEL_DIR)/src/memory/mapping_probe_read.S \
                          $(KERNEL_DIR)/src/shell/commands/cmd_mappingtest.c
MEMORY_OBSERVATION_SRCS += $(KERNEL_DIR)/src/memory/physical_fixture.c \
                          $(KERNEL_DIR)/src/shell/commands/cmd_phystest.c
MEMORY_OBSERVATION_SRCS += $(KERNEL_DIR)/src/memory/ram_map_fixture.c \
                          $(KERNEL_DIR)/src/shell/commands/cmd_rammap.c
MEMORY_OBSERVATION_SRCS += $(KERNEL_DIR)/src/memory/null_probe.c \
                          $(KERNEL_DIR)/src/memory/null_probe_match.c \
                          $(KERNEL_DIR)/src/memory/null_probe_read.S \
                          $(KERNEL_DIR)/src/shell/commands/cmd_lowmap.c
MEMORY_OBSERVATION_SRCS += $(KERNEL_DIR)/src/memory/image_snapshot_test.c \
                          $(KERNEL_DIR)/src/memory/protection_probe.c \
                          $(KERNEL_DIR)/src/memory/protection_probe_match.c \
                          $(KERNEL_DIR)/src/memory/protection_probe_access.S \
                          $(KERNEL_DIR)/src/shell/commands/cmd_wxtest.c
MEMORY_OBSERVATION_SRCS += $(KERNEL_DIR)/src/memory/guard_probe.c \
                          $(KERNEL_DIR)/src/memory/guard_probe_match.c \
                          $(KERNEL_DIR)/src/memory/guard_probe_access.S \
                          $(KERNEL_DIR)/src/memory/stack_test.c \
                          $(KERNEL_DIR)/src/shell/commands/cmd_stacktest.c
ifeq ($(IRQ_LATENCY),1)
MEMORY_OBSERVATION_SRCS += $(KERNEL_DIR)/src/memory/irq_latency_test.c \
                          $(KERNEL_DIR)/src/memory/stack_report.c \
                          $(KERNEL_DIR)/src/memory/warning_report.c \
                          $(KERNEL_DIR)/src/memory/irq_latency_stress.c \
                          $(KERNEL_DIR)/src/shell/commands/cmd_irqlatency.c
endif
LOCK_TEST_SRCS += $(KERNEL_DIR)/src/shell/commands/cmd_locktest.c \
                  $(KERNEL_DIR)/src/shell/commands/cmd_cpulocal.c
ALLOC_TEST_SRCS += $(KERNEL_DIR)/src/shell/commands/cmd_alloctest.c
ALLOC_TEST_SRCS += $(KERNEL_DIR)/src/memory/numa_allocation_test.c
ALLOC_TEST_SRCS += $(KERNEL_DIR)/src/core/numa_scheduler_test.c
BUILD_PROFILE_TEST_SRCS += $(KERNEL_DIR)/src/shell/commands/cmd_profiletest.c
endif
ifeq ($(ARCH_NEGATIVE_GP),1)
SELFTEST_CFLAGS += -DHOBBYOS_ARCH_NEGATIVE_GP=1
endif
MAX_CPUS ?= 2048
CFLAGS_KERNEL = -DHOBBYOS_MAX_CPUS=$(MAX_CPUS)u $(KERNEL_COMMON_FLAGS) $(KERNEL_C_POLICY_FLAGS) -std=gnu11 -MMD -MP $(KERNEL_WARNING_FLAGS) -Werror=implicit-function-declaration -Werror=incompatible-pointer-types -Werror=int-conversion $(KERNEL_EXTRA_CFLAGS) $(SELFTEST_CFLAGS)
ASFLAGS_KERNEL = $(KERNEL_COMMON_FLAGS) -DHOBBYOS_LOCK_VALIDATOR=$(LOCK_VALIDATOR) -DHOBBYOS_DEBUG_ASSERT=$(DEBUG_ASSERT) -DHOBBYOS_IRQ_LATENCY=$(IRQ_LATENCY) -DHOBBYOS_IRQ_ENTRY_DIAGNOSTIC=$(IRQ_ENTRY_DIAGNOSTIC) -DHOBBYOS_IRQ_LOCAL_TSC_ORDER=$(IRQ_LOCAL_TSC_ORDER)
ifeq ($(INPUT_TIMING),1)
ASFLAGS_KERNEL += -DHOBBYOS_INPUT_TIMING=1
endif
LDFLAGS_KERNEL = -T $(KERNEL_DIR)/link.ld -static -Bsymbolic -nostdlib -z max-page-size=0x1000

# Cores COnfiguration for SMP
SMP ?= 4
QEMU_SMP = $(SMP),sockets=1,cores=$(SMP),threads=1

# Note used to able serial porta on KNUP PCI 0x4000
CFLAGS_EFI += -DHOBBYOS_SERIAL_INCLUDE_KNUP_FALLBACK=1
CFLAGS_KERNEL += -DHOBBYOS_KERNEL_SERIAL_DEV_PORTS=1

all: hobbyos.img

# --- Bootloader ---

# Lista de Objetos do Bootloader (Main + Módulos da pasta src)
BOOT_OBJS = $(BOOT_DIR)/main.o \
			$(BOOT_DIR)/src/serial.o \
            $(BOOT_DIR)/src/utils.o \
            $(BOOT_DIR)/src/file.o \
            $(BOOT_DIR)/src/kernel_loader.o \
			$(BOOT_DIR)/src/mem.o \
			$(BOOT_DIR)/src/gop.o \
			$(BOOT_DIR)/src/acpi.o \
			$(BOOT_DIR)/src/font.o \
			$(BOOT_DIR)/src/bmp.o \
			$(BOOT_DIR)/src/starter.o

# 1. Regra para compilar o main.c
$(BOOT_DIR)/main.o: $(BOOT_DIR)/main.c
	$(CC) $(CFLAGS_EFI) -c $< -o $@

# 2. Regra genérica para compilar qualquer arquivo .c dentro de bootloader/src/
$(BOOT_DIR)/src/%.o: $(BOOT_DIR)/src/%.c
	$(CC) $(CFLAGS_EFI) -c $< -o $@

# 3. Linkagem (Junta main.o + utils.o + file.o + bibliotecas EFI)
bootx64.so: $(BOOT_OBJS)
	$(LD) -T $(LDSCRIPT) $(CRT0) $(BOOT_OBJS) $(LDFLAGS_EFI) -o $@

# 4. Criação do binário final EFI
BOOTX64.EFI: bootx64.so
	$(OBJCOPY) -j .text -j .sdata -j .data -j .dynamic -j .dynsym  -j .rel -j .rela -j .reloc --target=efi-app-$(ARCH) $< $@

# --- Kernel ---
KERNEL_SRCS = $(KERNEL_DIR)/src/core/entry.S \
			  $(KERNEL_DIR)/src/smp/cpu_topology.c \
			  $(KERNEL_DIR)/src/smp/cpu_topology_decode.c \
			  $(KERNEL_DIR)/src/smp/cpu_topology_boot.c \
			  $(KERNEL_DIR)/src/smp/cpu_topology_x86.c \
			  $(KERNEL_DIR)/src/smp/cpu_topology_report.c \
			  $(KERNEL_DIR)/kernel.c \
              $(KERNEL_DIR)/src/core/kernel_init.c \
              $(KERNEL_DIR)/src/core/panic.c \
              $(KERNEL_DIR)/src/core/clock.c \
              $(KERNEL_DIR)/src/core/clocksource.c \
              $(KERNEL_DIR)/src/core/tsc_clocksource.c \
              $(KERNEL_DIR)/src/core/tsc_qualification.c \
              $(KERNEL_DIR)/src/core/pvclock.c \
              $(KERNEL_DIR)/src/core/task_metrics.c \
			  $(KERNEL_DIR)/src/core/task_format.c \
			  $(KERNEL_DIR)/src/core/runtime_ready.c \
			  $(KERNEL_DIR)/src/core/diagnostics.c \
			  $(KERNEL_DIR)/src/core/build_profile.c \
			  $(KERNEL_DIR)/src/core/task_lifecycle.c \
              $(KERNEL_DIR)/src/graphics/splash.c \
              $(KERNEL_DIR)/src/utils/bitmap.c \
              $(KERNEL_DIR)/src/memory/gdt.c \
              $(KERNEL_DIR)/src/memory/pmem.c \
              $(KERNEL_DIR)/src/memory/numa_alloc.c \
              $(KERNEL_DIR)/src/memory/physical_contract.c \
              $(KERNEL_DIR)/src/memory/physical_translation.c \
              $(KERNEL_DIR)/src/memory/boot_address.c \
              $(KERNEL_DIR)/src/memory/mapping_core.c \
              $(KERNEL_DIR)/src/memory/cache_alias_history.c \
              $(KERNEL_DIR)/src/memory/owned_mapping.c \
			  $(KERNEL_DIR)/src/memory/device_origin.c \
              $(KERNEL_DIR)/src/memory/dma_buffer.c \
              $(KERNEL_DIR)/src/memory/paging.c \
              $(KERNEL_DIR)/src/memory/ram_map_plan.c \
              $(KERNEL_DIR)/src/memory/ram_map_boot.c \
              $(KERNEL_DIR)/src/memory/paging_entry.c \
              $(KERNEL_DIR)/src/memory/paging_build.c \
              $(KERNEL_DIR)/src/memory/image_permissions.c \
              $(KERNEL_DIR)/src/memory/image_permissions_boot.c \
              $(KERNEL_DIR)/src/memory/image_walk.c \
              $(KERNEL_DIR)/src/memory/stack_domain.c \
              $(KERNEL_DIR)/src/memory/stack_map.c \
              $(KERNEL_DIR)/src/memory/kernel_stack.c \
              $(KERNEL_DIR)/src/memory/stack_fault.c \
              $(KERNEL_DIR)/src/memory/bootstrap_claim.c \
              $(KERNEL_DIR)/src/memory/bootstrap_tables.c \
              $(KERNEL_DIR)/src/memory/bootstrap_lifetime.c \
              $(KERNEL_DIR)/src/memory/low_fault.c \
              $(KERNEL_DIR)/src/memory/cache_attributes.c \
              $(KERNEL_DIR)/src/memory/tlb_interval.c \
              $(KERNEL_DIR)/src/memory/tlb_deferred.c \
              $(KERNEL_DIR)/src/memory/kernel_tlb.c \
              $(KERNEL_DIR)/src/smp/cpu_request.c \
              $(KERNEL_DIR)/src/smp/cpu_request_state.c \
              $(KERNEL_DIR)/src/memory/heap.c \
              $(KERNEL_DIR)/src/graphics/graphics.c \
              $(KERNEL_DIR)/src/acpi/acpi.c \
              $(KERNEL_DIR)/src/acpi/aml_static.c \
              $(KERNEL_DIR)/src/acpi/board.c \
              $(KERNEL_DIR)/src/acpi/boot_error.c \
              $(KERNEL_DIR)/src/acpi/numa_plan.c \
              $(KERNEL_DIR)/src/acpi/numa_topology.c \
              $(KERNEL_DIR)/src/acpi/numa_report.c \
              $(KERNEL_DIR)/src/acpi/madt.c \
              $(KERNEL_DIR)/src/apic/legacy_pic.c \
              $(KERNEL_DIR)/src/cpu/cpu.c \
              $(KERNEL_DIR)/src/cpu/cache_maintenance.c \
              $(KERNEL_DIR)/src/cpu/control_policy.c \
              $(KERNEL_DIR)/src/cpu/mmio.c \
              $(KERNEL_DIR)/src/apic/lapic.c \
              $(KERNEL_DIR)/src/apic/lapic_delivery.c \
              $(KERNEL_DIR)/src/apic/ioapic.c \
              $(KERNEL_DIR)/src/timer/hpet.c \
			  $(KERNEL_DIR)/src/graphics/console.c \
			  $(KERNEL_DIR)/src/graphics/terminal.c \
			  $(KERNEL_DIR)/src/core/idt.c \
			  $(KERNEL_DIR)/src/core/interrupts.c \
			  $(KERNEL_DIR)/src/core/interrupt_context.c \
			  $(KERNEL_DIR)/src/core/irq_bootstrap.c \
			  $(KERNEL_DIR)/src/core/interrupt_stubs.S \
			  $(KERNEL_DIR)/src/libc/memory.c \
			  $(KERNEL_DIR)/src/drivers/ps2.c \
              $(KERNEL_DIR)/src/drivers/keyboard.c \
				  $(KERNEL_DIR)/src/libc/string.c \
				  $(FORMAT_TEST_SRCS) \
				  $(ASSERT_TEST_SRCS) \
				  $(ARCH_TEST_SRCS) \
			  $(KERNEL_DIR)/src/shell/shell.c $(SERIAL_CONSOLE_SRCS) \
			  $(KERNEL_DIR)/src/shell/diagnostic_result.c \
			  $(KERNEL_DIR)/src/shell/commands/registry.c \
			  $(KERNEL_DIR)/src/shell/commands/cmd_help.c \
			  $(KERNEL_DIR)/src/shell/commands/cmd_clear.c \
			  $(KERNEL_DIR)/src/shell/commands/cmd_version.c \
			  $(KERNEL_DIR)/src/shell/commands/cmd_mem.c \
			  $(KERNEL_DIR)/src/shell/commands/cmd_cpu.c \
		      $(KERNEL_DIR)/src/shell/commands/cmd_pci.c \
			  $(KERNEL_DIR)/src/shell/commands/cmd_acpi.c \
			  $(KERNEL_DIR)/src/shell/commands/cmd_echo.c \
			  $(KERNEL_DIR)/src/shell/commands/cmd_ps.c \
			  $(KERNEL_DIR)/src/shell/commands/cmd_kill.c \
			  $(KERNEL_DIR)/src/shell/commands/taskman_view.c \
			  $(KERNEL_DIR)/src/shell/commands/cmd_taskman.c \
			  $(DIAGNOSTIC_COMMAND_SRCS) \
			  $(LOCK_TEST_SRCS) \
			  $(ALLOC_TEST_SRCS) \
			  $(BUILD_PROFILE_TEST_SRCS) \
			  $(MEMORY_OBSERVATION_SRCS) \
			  $(IRQ_LATENCY_SRCS) \
			  $(CONCURRENCY_MEASUREMENT_SRCS) \
              $(LOCK_VALIDATOR_SRCS) \
			  $(KERNEL_DIR)/src/core/irq_stats.c \
			  $(KERNEL_DIR)/src/power/power.c \
              $(KERNEL_DIR)/src/power/efi_reset.c \
              $(KERNEL_DIR)/src/power/pci_reset.c \
              $(KERNEL_DIR)/src/power/reset_mmio.c \
              $(KERNEL_DIR)/src/power/pm1_mmio.c \
              $(KERNEL_DIR)/src/power/sleep_mmio.c \
              $(KERNEL_DIR)/src/power/efi_reset_call.S \
              $(KERNEL_DIR)/src/power/legacy_reset.c \
              $(KERNEL_DIR)/src/power/legacy_reset_entry.S \
              $(KERNEL_DIR)/src/power/power_sequence.c \
              $(KERNEL_DIR)/src/power/power_smp.c \
			  $(KERNEL_DIR)/src/shell/commands/cmd_power.c \
			  $(KERNEL_DIR)/src/acpi/sleep.c \
			  $(KERNEL_DIR)/src/drivers/timer.c \
			  $(KERNEL_DIR)/src/drivers/pci.c \
			  $(KERNEL_DIR)/src/drivers/pci_ecam.c \
			  $(KERNEL_DIR)/src/drivers/device_registry.c \
			  $(KERNEL_DIR)/src/drivers/driver_lifecycle.c \
			  $(KERNEL_DIR)/src/drivers/pci_dma.c \
			  $(KERNEL_DIR)/src/drivers/pci_descriptors.c \
			  $(KERNEL_DIR)/src/drivers/watchdog/intel_tco.c \
			  $(KERNEL_DIR)/src/cpu/tss.c \
			  $(KERNEL_DIR)/src/drivers/watchdog/acpi_wdat.c \
			  $(KERNEL_DIR)/src/drivers/watchdog/acpi_wddt.c \
			  $(KERNEL_DIR)/src/drivers/watchdog/acpi_wdrt.c \
			  $(KERNEL_DIR)/src/drivers/usb/xhci/xhci_dma.c \
			  $(KERNEL_DIR)/src/drivers/usb/xhci/usb_ownership.c \
			  $(KERNEL_DIR)/src/drivers/usb/xhci/xhci.c \
			  $(KERNEL_DIR)/src/drivers/usb/xhci/usb_hub.c \
			  $(KERNEL_DIR)/src/drivers/usb/xhci/usb_hotplug.c \
			  $(KERNEL_DIR)/src/core/spinlock.c \
              $(KERNEL_DIR)/src/core/preempt.c \
              $(KERNEL_DIR)/src/smp/cpu_local.c \
			  $(KERNEL_DIR)/src/core/timers.c \
			  $(KERNEL_DIR)/src/core/dpc.c \
			  $(KERNEL_DIR)/src/core/switch.S \
			  $(KERNEL_DIR)/src/core/scheduler.c \
			  $(KERNEL_DIR)/src/core/reschedule_ipi.c \
			  $(KERNEL_DIR)/src/core/rcu.c \
			  $(KERNEL_DIR)/src/core/rcu_runtime.c \
			  $(KERNEL_DIR)/src/core/task_registry.c \
			  $(KERNEL_DIR)/src/core/task_state.c \
			  $(KERNEL_DIR)/src/core/scheduler_selection.c \
			  $(KERNEL_DIR)/src/core/scheduler_runqueue.c \
			  $(KERNEL_DIR)/src/core/task_observation.c \
			  $(KERNEL_DIR)/src/core/task_observation_cut.c \
			  $(KERNEL_DIR)/src/core/scheduler_accounting.c \
			  $(KERNEL_DIR)/src/core/semaphore.c \
			  $(KERNEL_DIR)/src/drivers/serial.c \
			  $(KERNEL_DIR)/src/smp/smp_boot.c \
			  $(KERNEL_DIR)/src/smp/ap_entry.S \
			  $(KERNEL_DIR)/src/smp/trampoline.S \
			  $(KERNEL_DIR)/src/smp/smp_topology.c \
			  $(KERNEL_DIR)/src/core/input_queue.c \
			  $(KERNEL_DIR)/src/core/input_router.c \
			  $(KERNEL_DIR)/src/core/modal_session.c \
			  $(KERNEL_DIR)/src/core/modal_ui.c

# Separa quem é .c e quem é .S
KERNEL_C_SRCS = $(filter %.c, $(KERNEL_SRCS))
KERNEL_ASM_SRCS = $(filter %.S, $(KERNEL_SRCS))

# Define a lista de objetos finais (.o) combinando os dois tipos
KERNEL_OBJS = $(KERNEL_C_SRCS:.c=.o) $(KERNEL_ASM_SRCS:.S=.o)
KERNEL_DEPS = $(KERNEL_OBJS:.o=.d)
BOOT_DEPS = $(BOOT_OBJS:.o=.d)

# graphics.c/.h are protected by the TASKMAN visual-maintenance contract.
# Keep their two legacy public definitions untouched until that maintenance.
$(KERNEL_DIR)/src/graphics/graphics.o: CFLAGS_KERNEL += -Wno-missing-prototypes

# Prevent GCC from recognizing the kernel's own byte loops as libc calls.
$(KERNEL_DIR)/src/libc/memory.o: CFLAGS_KERNEL += -fno-tree-loop-distribute-patterns

# Regra para compilar .c
# Changing lab UART or returning to TX-only must invalidate old objects
# even on an incremental image build. Keep the stamp outside the inputs.
.PHONY: serial-profile-check
artifacts/build/serial-profile: serial-profile-check
	@mkdir -p $(@D)
	@printf '%s\n' '$(SERIAL_CONSOLE) $(SERIAL_CONSOLE_IO) $(SELFTEST) $(DEBUG_ASSERT) $(SERIAL_PROOF_DIAGNOSTIC) $(SERIAL_PROOF_CONTROL) $(SERIAL_WORKLOAD_CONTROL) $(SERIAL_WORKLOAD_IO) $(SERIAL_WORKLOAD_REBOOT) $(SERIAL_PLATFORM_CONTROL)' > $@.tmp
	@cmp -s $@.tmp $@ && rm -f $@.tmp || mv $@.tmp $@

artifacts/build/cpu-profile: serial-profile-check
	@mkdir -p $(@D)
	@printf '%s\n' '$(MAX_CPUS)' > $@.tmp
	@cmp -s $@.tmp $@ && rm -f $@.tmp || mv $@.tmp $@

artifacts/build/boot-profile: serial-profile-check
	@mkdir -p $(@D)
	@printf '%s\n' '$(BOOT_MENU)' > $@.tmp
	@cmp -s $@.tmp $@ && rm -f $@.tmp || mv $@.tmp $@

$(BOOT_OBJS): artifacts/build/boot-profile

artifacts/build/measurement-profile: serial-profile-check
	@mkdir -p $(@D)
	@printf '%s\n' '$(MEASUREMENT_PLAN) $(SERIAL_WORKLOAD_MEASURE) $(LOCK_VALIDATOR) $(CONCURRENCY_MEASURE) $(CONCURRENCY_WAKE_BATCHES) $(IRQ_LATENCY) $(SERIAL_PROOF_ID) $(IRQ_SMT_DIAGNOSTIC) $(IRQ_SMT_GUARD) $(INPUT_TIMING) $(BACKGROUND_PROBE) $(SCALING_PROBE)' > $@.tmp
	@cmp -s $@.tmp $@ && rm -f $@.tmp || mv $@.tmp $@

$(KERNEL_OBJS): artifacts/build/serial-profile artifacts/build/cpu-profile artifacts/build/measurement-profile

ifneq ($(filter 00 11,$(SELFTEST)$(MEASUREMENT_PLAN)),)
$(KERNEL_DIR)/kernel.o: CFLAGS_KERNEL += -DHOBBYOS_IMAGE_SOURCE=\"$(shell python3 -B scripts/serial-build-id.py)\"
$(KERNEL_DIR)/kernel.o: serial-profile-check
endif

ifeq ($(SERIAL_CONSOLE),1)
SERIAL_BUILD_ID := $(shell python3 -B scripts/serial-build-id.py)
$(KERNEL_DIR)/src/shell/serial_console.o: CFLAGS_KERNEL += -DHOBBYOS_SERIAL_BUILD=0x$(SERIAL_BUILD_ID)ULL
$(KERNEL_DIR)/src/shell/serial_console.o: serial-profile-check
endif

ifeq ($(SERIAL_WORKLOAD_CONTROL),1)
WORKLOAD_BUILD_ID := $(shell python3 -B scripts/serial-build-id.py)
$(KERNEL_DIR)/src/shell/serial_workload_control.o: CFLAGS_KERNEL += -DHOBBYOS_WORKLOAD_BUILD=0x$(WORKLOAD_BUILD_ID)ULL
$(KERNEL_DIR)/src/shell/serial_workload_control.o: serial-profile-check
endif

$(KERNEL_DIR)/%.o: $(KERNEL_DIR)/%.c
	$(CC) $(CFLAGS_KERNEL) -c $< -o $@

# NOVA REGRA: Regra para compilar .S (Assembly)
$(KERNEL_DIR)/%.o: $(KERNEL_DIR)/%.S
	$(CC) $(ASFLAGS_KERNEL) -c $< -o $@

$(KERNEL_DIR)/src/smp/trampoline.o: $(KERNEL_DIR)/src/cpu/control_policy_bits.h $(KERNEL_DIR)/src/memory/paging_boot_bits.h

# Linkagem Final do Kernel
kernel.elf: $(KERNEL_OBJS)
	$(LD) $(LDFLAGS_KERNEL) -o $@ $(KERNEL_OBJS)

-include $(KERNEL_DEPS) $(BOOT_DEPS)

# --- Imagem ---
hobbyos.img: BOOTX64.EFI kernel.elf $(BOOT_DIR)/startup.nsh
	dd if=/dev/zero of=$@ bs=1M count=64
	mformat -i $@ -F ::
	mmd -i $@ ::/EFI
	mmd -i $@ ::/EFI/BOOT
	mmd -i $@ ::/EFI/fonts
	mmd -i $@ ::/EFI/images
	mcopy -i $@ BOOTX64.EFI ::/EFI/BOOT/BOOTX64.EFI
	mcopy -i $@ kernel.elf ::/kernel.elf
	mcopy -i $@ $(BOOT_DIR)/fonts/zap-light16.psf ::/EFI/fonts/zap-light16.psf
	mcopy -i $@ $(BOOT_DIR)/images/logo.bmp ::/EFI/images/logo.bmp
	mcopy -i $@ $(BOOT_DIR)/startup.nsh ::/startup.nsh

clean:
	# Artefatos do diretório raiz
	rm -f bootx64.so BOOTX64.EFI kernel.elf hobbyos.img

	# Objetos do bootloader (recursivo)
	find $(BOOT_DIR) -type f -name "*.o" -delete
	find $(BOOT_DIR) -type f -name "*.d" -delete

	# Objetos do kernel (recursivo)
	find $(KERNEL_DIR) -type f -name "*.o" -delete
	find $(KERNEL_DIR) -type f -name "*.d" -delete
	find $(KERNEL_DIR) -type f -name "*.su" -delete


QEMU ?= qemu-system-x86_64
ACCEL ?= auto
MACHINE ?= q35
MEM ?= 2G
OVMF_FD ?=
OVMF_CODE ?=
OVMF_VARS ?=
JOBS ?= 2
HMP ?= info status
TEXT ?=
ENTER ?= 0
KEY ?= esc
TIMEOUT ?= 45
PATTERN ?=
HOBBYOS_VALIDATION_CONTRACT ?= guarded-kernel-stacks

image: hobbyos.img

# Assemble already-qualified role payloads into a separate GRUB test image.
# This target never invokes grub-install and never names a block device.
.PHONY: grub-test-image
grub-test-image:
	@test -n "$(GRUB_MENU_ROLES)" -a -n "$(GRUB_MENU_OUTPUT)" -a -n "$(GRUB_MENU_UART)"
	python3 -B scripts/build-grub-workload-menu.py --roles "$(GRUB_MENU_ROLES)" --output "$(GRUB_MENU_OUTPUT)" --physical-uart "$(GRUB_MENU_UART)"

production-image:
	+$(MAKE) clean
	+$(MAKE) hobbyos.img SELFTEST=0 SELFTEST_AUTORUN=0 FORMAT_TEST=0 \
		ASSERT_TEST=0 ARCH_TEST=0 ARCH_NEGATIVE_GP=0 DEBUG_ASSERT=0 IRQ_LATENCY=0 \
		SERIAL_CONSOLE=0 SERIAL_PLATFORM_CONTROL=0 SERIAL_PROOF_DIAGNOSTIC=0 SERIAL_PROOF_CONTROL=0 SERIAL_WORKLOAD_CONTROL=0 SERIAL_WORKLOAD_MEASURE=0 SERIAL_WORKLOAD_REBOOT=0 MEASUREMENT_PLAN=0 CONCURRENCY_MEASURE=0 LOCK_VALIDATOR=0 TSC_CLOCK_TEST=0 KERNEL_EXTRA_CFLAGS=
	@HOBBYOS_VALIDATION_CONTRACT='$(HOBBYOS_VALIDATION_CONTRACT)' bash scripts/verify-production-test-policy.sh

production-test-policy:
	@HOBBYOS_VALIDATION_CONTRACT='$(HOBBYOS_VALIDATION_CONTRACT)' bash scripts/verify-production-test-policy.sh

kernel-check:
	bash scripts/kernel-check.sh "$(JOBS)" "artifacts/build/kernel-check-j$(JOBS).log"

deps-check:
	SCOPE=$(or $(SCOPE),all) ARCH='$(ARCH)' CC='$(CC)' LD='$(LD)' OBJCOPY='$(OBJCOPY)' QEMU='$(QEMU)' EFIINC='$(EFIINC)' EFILIB='$(EFILIB)' OVMF_FD='$(OVMF_FD)' OVMF_CODE='$(OVMF_CODE)' OVMF_VARS='$(OVMF_VARS)' ACCEL='$(ACCEL)' scripts/check-deps.sh

deps-check-kernel:
	$(MAKE) deps-check SCOPE=kernel

deps-check-image:
	$(MAKE) deps-check SCOPE=image

deps-check-qemu:
	$(MAKE) deps-check SCOPE=qemu

run: hobbyos.img
	@SMP='$(SMP)' ACCEL='$(ACCEL)' MACHINE='$(MACHINE)' MEM='$(MEM)' QEMU='$(QEMU)' OVMF_FD='$(OVMF_FD)' OVMF_CODE='$(OVMF_CODE)' OVMF_VARS='$(OVMF_VARS)' scripts/qemu-run.sh

qemu-agent-start: hobbyos.img
	@SMP='$(SMP)' ACCEL='$(ACCEL)' MACHINE='$(MACHINE)' MEM='$(MEM)' QEMU='$(QEMU)' OVMF_FD='$(OVMF_FD)' OVMF_CODE='$(OVMF_CODE)' OVMF_VARS='$(OVMF_VARS)' scripts/qemu-agent.sh start
qemu-agent-status:
	@scripts/qemu-agent.sh status
qemu-agent-monitor:
	@python3 scripts/qemu_hmp.py --socket .qemu/hmp.sock command '$(HMP)'
qemu-agent-type:
	@python3 scripts/qemu_hmp.py --socket .qemu/hmp.sock text '$(TEXT)' $(if $(filter 1 yes true,$(ENTER)),--enter,)
qemu-agent-key:
	@python3 scripts/qemu_hmp.py --socket .qemu/hmp.sock key '$(KEY)'
qemu-agent-logs:
	@scripts/qemu-agent.sh logs
qemu-agent-stop:
	@scripts/qemu-agent.sh stop
qemu-agent-wait:
	@scripts/wait-for-log.sh .qemu/qemu-serial.log '$(PATTERN)' '$(TIMEOUT)'
test-clock-matrix: hobbyos.img
	@bash scripts/test-clock-matrix.sh
test-taskman-visual:
	@bash scripts/test-taskman-visual.sh focused
test-interrupt-bringup:
	@bash scripts/test-interrupt-bringup.sh all

test-timer-clockevent:
	@bash scripts/test-timer-clockevent.sh all
selftest-kernel:
	@$(MAKE) kernel-check SELFTEST=1 SELFTEST_AUTORUN=1

# Teste básico - hub simples
run-hub: hobbyos.img
	qemu-system-x86_64 \
		-machine q35,accel=kvm \
		-cpu host \
		-m 2G \
		-bios /usr/share/ovmf/OVMF.fd \
		-drive file=hobbyos.img,format=raw,cache=writeback \
		-serial file:qemu-serial.log \
		-device nec-usb-xhci,id=xhci \
		-device usb-hub,bus=xhci.0,port=1 \
		-device usb-kbd,bus=xhci.0,port=1.1

# Teste avançado - múltiplos dispositivos
run-hub-multi: hobbyos.img
	qemu-system-x86_64 \
		-machine q35,accel=kvm \
		-cpu host \
		-m 2G \
		-bios /usr/share/ovmf/OVMF.fd \
		-drive file=hobbyos.img,format=raw,cache=writeback \
		-serial stdio \
		-device nec-usb-xhci,id=xhci \
		-device usb-hub,bus=xhci.0,port=1 \
		-device usb-kbd,bus=xhci.0,port=1.1 \
		-device usb-kbd,bus=xhci.0,port=1.2

# liga watch do XHCI de dump: xhci_set_debug_flags(XHCI_DBG_WATCH | XHCI_DBG_DUMP);

# to use SERIAL PORT (KNUP): sudo picocom -b 115200 /dev/ttyUSB0

stack-check:
	@$(MAKE) kernel-check JOBS=$(or $(JOBS),2) KERNEL_EXTRA_CFLAGS=-fstack-usage
	@python3 scripts/check-stack-usage.py --limit 2048
