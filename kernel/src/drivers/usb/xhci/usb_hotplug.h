#ifndef USB_HOTPLUG_H
#define USB_HOTPLUG_H

#include <stdint.h>
#include <stdbool.h>
#include "../../../core/timers.h"
#include "usb_hub.h"
#include "usb_ownership.h"

/* xHCI MaxPorts and Port ID are eight-bit fields. Zero is reserved for
 * hub polling and never identifies a root or a downstream hub port. */
#define USB_ROOT_PORT_LIMIT UINT8_MAX

/* A failed Address Device with a verified, fully retired unpublished slot.
 * Only the root hotplug worker may schedule another enumeration. */
#define XHCI_ROOT_ADDRESS_RETRY (-1)

typedef enum
{
    HP_STATE_IDLE = 0,
    HP_STATE_WAIT_CONNECTION_STABLE,
    HP_STATE_RESET_PORT,
    HP_STATE_WAIT_RESET,
    HP_STATE_ADDRESS_DEVICE,
    HP_STATE_CONFIGURE_DEVICE,
    HP_STATE_DONE,
    HP_STATE_ERROR
} hp_state_t;

typedef struct
{
    hp_state_t state;
    uint8_t root_port_1based;
    uint8_t retries;
    uint8_t address_retries;
    uint32_t flags;
    uint8_t slot_id;
    uint8_t readiness_active;
    usb_root_owner_t owner;
    uint64_t pending_ticket, pending_generation;
    uint8_t retired_slot;
    bool retirement_busy, retirement_failed;
} hp_port_context_t;

typedef struct
{
    uint8_t initialized;
    bool failed;
    bool pending_retries;
    uint64_t poll_completions;
    uint32_t active_enumerations;
    uint64_t activity_generation;
    uint64_t last_activity_ns;
} usb_hotplug_readiness_snapshot_t;

void usb_hotplug_init(unsigned hc);
/* Block new work before waiting for the controller's IRQ and worker pins.
 * This does not retire ports or tickets. Quiesce after those pins drain. */
void usb_hotplug_close_admission(unsigned hc);
bool usb_hotplug_quiesce(unsigned hc);

void usb_hotplug_handle_root_port_status(unsigned hc, uint8_t root_port_1based, uint32_t portsc);

bool usb_hotplug_begin_root(unsigned hc, uint8_t port, uint64_t *generation);
bool usb_hotplug_root_address(unsigned hc, uint8_t port, uint64_t generation, uint8_t slot);
bool usb_hotplug_finish_root(unsigned hc, uint8_t port, uint64_t generation, bool success);
bool usb_hotplug_root_current(unsigned hc, uint8_t port, uint64_t generation);
bool usb_hotplug_root_identity(unsigned hc, uint8_t port, uint64_t *generation);

/* A failed queue submission leaves a per-port obligation. The controller
 * worker retries these even if no hardware events arrive. */
bool usb_hotplug_has_pending(unsigned hc);
void usb_hotplug_process_pending(unsigned hc);
bool usb_hotplug_controller_readiness(unsigned hc, usb_hotplug_readiness_snapshot_t *out);
bool usb_hotplug_readiness_snapshot(usb_hotplug_readiness_snapshot_t *out);
bool usb_hotplug_owner_snapshot(unsigned hc, uint8_t port, usb_root_owner_t *out);

#endif
