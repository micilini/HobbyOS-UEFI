#ifndef DEVICE_REGISTRY_H
#define DEVICE_REGISTRY_H

#include <stdbool.h>
#include <stdint.h>

#define DEVICE_ACPI_ID(index) (UINT32_C(0x10000) + (uint32_t)(index))
#define DEVICE_PCI_ID(index)  (UINT32_C(0x20000) + (uint32_t)(index))
#define DEVICE_ECAM_ID(bus)   (UINT32_C(0x30000) + (uint32_t)(bus))
#define DEVICE_IRQ_RUNTIME_ID UINT32_C(0x40000)
/* Reserved for an unresolved dependency name. Neither zero nor this value
 * may identify a registered instance. */
#define DEVICE_MISSING_ID UINT32_MAX

#define DEVICE_REGISTRY_LIMIT (256u + 1024u + 256u + 1u)
#define DEVICE_RESOURCE_LIMIT 16u
#define DEVICE_DEPENDENCY_LIMIT 16u

typedef enum {
    DEVICE_MMIO, DEVICE_IO, DEVICE_VECTOR, DEVICE_GSI
} device_resource_kind_t;

typedef struct {
    device_resource_kind_t kind;
    uint64_t first, bytes;
} device_resource_t;

typedef enum {
    DEVICE_FOUND, DEVICE_WAITING, DEVICE_STARTING, DEVICE_READY, DEVICE_REFUSED, DEVICE_FAILED
} device_state_t;

typedef enum {
    DEVICE_NONE, DEVICE_NO_DRIVER, DEVICE_DRIVER_BUSY, DEVICE_UNSUPPORTED,
    DEVICE_INVALID_RESOURCE, DEVICE_INVALID_DEPENDENCY, DEVICE_CAPACITY,
    DEVICE_RESOURCE_BUSY, DEVICE_MISSING_SUPPLIER, DEVICE_SUPPLIER_PENDING,
    DEVICE_SUPPLIER_FAILED, DEVICE_DEPENDENCY_CYCLE, DEVICE_START_FAILED
} device_reason_t;

typedef struct {
    uint64_t generation;
    uint32_t id;
    device_state_t state;
    device_reason_t reason;
    uint32_t owner;       /* Self when claimed, incumbent on conflict, otherwise zero. */
    uint32_t supplier;    /* Dependency that prevented activation, otherwise zero. */
    bool claimed;
    unsigned resource_count, dependency_count;
    device_resource_t resources[DEVICE_RESOURCE_LIMIT];
    uint32_t dependencies[DEVICE_DEPENDENCY_LIMIT];
} device_instance_t;

/* A single runtime initialization thread builds the registry from zero.
 * Only that producer can query it before freeze. Other threads must observe
 * device_registry_frozen() before reading the immutable result. */
bool device_registry_add(uint32_t id);
/* The half-open interval uses bytes for MMIO and I/O, interrupt numbers for
 * vectors and GSIs. Repeating an identical declaration is harmless. Invalid
 * or excess declarations reject the instance before it can claim anything. */
bool device_registry_request(uint32_t id, device_resource_kind_t kind,
                             uint64_t first, uint64_t bytes);
bool device_registry_depend(uint32_t id, uint32_t supplier_id);
bool device_registry_refuse(uint32_t id, device_reason_t reason);
/* Resolve outstanding dependencies without starting drivers or claiming
 * resources. A direct begin also checks its own dependencies afresh. */
void device_registry_refresh(void);

/* Begin acquires the whole set or nothing. Only a successful begin permits
 * driver activation. A failed driver may have touched hardware and keeps its
 * reservations. No instance can begin twice. */
bool device_registry_begin(uint32_t id);
bool device_registry_finish(uint32_t id, bool success);
bool device_registry_freeze(void);
bool device_registry_frozen(void);

unsigned device_registry_count(void);
const device_instance_t *device_registry_at(unsigned index);
const device_instance_t *device_registry_find(uint32_t id);
const char *device_state_name(device_state_t state);
const char *device_reason_name(device_reason_t reason);
const char *device_resource_name(device_resource_kind_t kind);

#endif
