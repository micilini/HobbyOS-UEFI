#ifndef PCI_H
#define PCI_H

#include <stdint.h>
#include <stdbool.h>
#include "../acpi/acpi.h"
#include "../core/interrupt_vectors.h"

/* Retained segment-zero functions. Remaining present functions are counted
 * as omitted, never handed to a driver, and force a partial report. */
#define PCI_INVENTORY_LIMIT 1024u
#define PCI_ENDPOINT_BARS 6u
/* Driver aperture. Discovery reads assigned BARs without probing their size. */
#define PCI_XHCI_REGISTER_BYTES (UINT64_C(1) << 20)

typedef struct
{
    uint16_t VendorID;
    uint16_t DeviceID;
    uint16_t Command;
    uint16_t Status;
    uint8_t RevisionID;
    uint8_t ProgIF;
    uint8_t Subclass;
    uint8_t Class;
    uint8_t CacheLineSize;
    uint8_t LatencyTimer;
    uint8_t HeaderType;
    uint8_t BIST;
} __attribute__((packed)) PciDeviceHeader;

typedef struct
{
    uint8_t CapID;
    uint8_t NextCap;
} __attribute__((packed)) PciCapabilityHeader;

#define PCI_MSI_CTL_ENABLE (1u << 0)
#define PCI_MSI_CTL_MMC_MASK (0x000Eu)
#define PCI_MSI_CTL_MME_MASK (0x0070u)
#define PCI_MSI_CTL_64BIT (1u << 7)
#define PCI_MSI_CTL_PERVEC_MASK (1u << 8)

typedef struct
{
    uint64_t BaseAddress;
    uint16_t PciSegmentGroupNumber;
    uint8_t StartBus;
    uint8_t EndBus;
    uint32_t Reserved;
} __attribute__((packed)) McfgDeviceConfig;

typedef struct
{
    AcpiSdtHeader Header;
    uint64_t Reserved;
} __attribute__((packed)) McfgHeader;

typedef struct
{
    uint64_t device_address;
    uint64_t capability_address;
    uint32_t destination_apic_id;
    uint8_t vector;
    uint8_t prepared;
    uint8_t enabled;
    uint8_t polling;
} pci_msi_snapshot_t;

/* One boot producer enumerates functions, matches drivers, activates owners,
 * then freezes the device registry. pci_list_devices only reads that result. */
void pci_init(void);
typedef struct {
    const char *status;
    unsigned functions, omitted, errors, deferred, controllers;
} pci_summary_t;
bool pci_inventory_summary(pci_summary_t *out);
/* Resolve a firmware byte in segment zero, bus zero. Reads only. The caller
 * must independently authorize the exact offset and value from the FADT.
 * Recheck immediately before use. Published ECAM views live for this boot. */
void *pci_root_reset_byte(uint8_t slot, uint8_t function, uint16_t offset);
unsigned pci_xhci_planned_count(void);
bool pci_xhci_activation_matches(unsigned hc, uint64_t base, uint64_t source,
                                 uint32_t owner, uint64_t generation);
bool pci_discovered_xhci_extent(uint64_t source, uint64_t *physical, uint64_t *bytes);
bool pci_dma_prepare_coherent(uint64_t device_addr);
/* A false return is not permission to poll. Boot must independently verify
 * the device identity and every interrupt source before selecting polling. */
bool pci_msi_prepare(uint64_t device_addr, uint8_t vector,
                     uint32_t destination_apic_id);
bool pci_msi_enable(uint64_t device_addr);
bool pci_msi_disable(uint64_t device_addr);
bool pci_msi_enable_prepared_on(uint64_t pci_function);
bool pci_msi_snapshot_on(uint64_t pci_function, pci_msi_snapshot_t *out);
/* Compatibility views of controller zero only. */
bool pci_msi_enable_prepared(void);
bool pci_msi_snapshot(pci_msi_snapshot_t *out);

/* The owner and generation are the persistent PCI reservation, not the
 * driver's per-restart work generation. The driver serializes lifecycle
 * transitions. First mask interrupts, then drain software and prove HC halt
 * before stop_dma. Its deadline is absolute monotonic uptime in milliseconds.
 * Only the PCI part of the stop is certified here. A failed step never
 * authorizes reclamation. Restore keeps MSI masked until service release. */
bool pci_xhci_mask_irq(uint64_t pci_function, uint32_t owner, uint64_t generation);
bool pci_xhci_stop_dma(uint64_t pci_function, uint32_t owner, uint64_t generation,
                       uint64_t deadline_ms);
/* Check the stopped function before touching its BAR on a retry. A failed
 * hardware recheck invalidates the proof. Restore independently checks it. */
bool pci_xhci_verify_stopped(uint64_t pci_function, uint32_t owner, uint64_t generation);
bool pci_xhci_restore_master(uint64_t pci_function, uint32_t owner, uint64_t generation);

void pci_list_devices(void);

#endif
