#ifndef DMA_BUFFER_H
#define DMA_BUFFER_H
#include "owned_mapping.h"

typedef enum { DMA_OWNED, DMA_IN_FLIGHT, DMA_COMPLETED, DMA_PERSISTENT,
               DMA_UNCERTAIN } dma_lifetime_t;
typedef struct {
    mapping_handle_t handle;
    void *cpu;
    uint64_t device_address, maximum_address;
    size_t requested_bytes, backing_bytes, alignment;
} dma_buffer_t;

/* maximum_address is inclusive, including UINT64_MAX. The last backing byte
 * satisfies both this limit and PMM's exclusive reachability ceiling. Backing
 * is contiguous WB RAM and entirely zeroed before publication. Alignment is a
 * power of two; page backing preserves stricter requested alignments.
 * These calls never remove the permanent RAM mapping. Release requires proven
 * device retirement; a timeout is DMA_UNCERTAIN, not completion. Unknown
 * ownership retains storage. No automatic stack/heap bouncing is provided.
 */
mapping_status_t dma_buffer_allocate(size_t bytes, size_t alignment,
                                     uint64_t maximum_address, dma_buffer_t *out);
mapping_status_t dma_buffer_release(mapping_handle_t handle);
bool dma_buffer_state(mapping_handle_t handle, dma_lifetime_t state);
bool dma_buffer_lookup(const void *cpu, size_t bytes, dma_buffer_t *out,
                       uint64_t *device_address);
bool dma_buffer_address(const dma_buffer_t *buffer, size_t offset, size_t bytes,
                        uint64_t *device_address);
bool dma_buffer_device_view(uint64_t device_address, size_t bytes,
                            uint64_t maximum_address, void **cpu);

/* A device session lives at a stable address for the lifetime of the driver.
 * Start with zeroed storage. Only the DMA implementation mutates its fields.
 * The ordinary buffer API above cannot access a session's allocations. */
typedef struct { uint32_t id; uint64_t generation; } dma_owner_t;
typedef struct {
    dma_owner_t owner;
    uint64_t maximum;
    unsigned users;
    bool accepting, isolated, retiring, retired;
} dma_session_t;
typedef struct {
    dma_owner_t owner;
    unsigned buffers, persistent, in_flight, uncertain, users;
    uint64_t bytes;
    bool accepting, isolated, retired;
} dma_session_snapshot_t;

bool dma_buffer_owner(mapping_handle_t handle, dma_owner_t *out, dma_lifetime_t *state);
bool dma_session_open(dma_session_t *s, dma_owner_t owner, uint64_t maximum);
bool dma_session_close(dma_session_t *s, dma_owner_t owner);
bool dma_session_snapshot(dma_session_t *s, dma_owner_t owner, dma_session_snapshot_t *out);
bool dma_session_retire(dma_session_t *s, dma_owner_t owner, bool stopped, bool drained);
mapping_status_t dma_session_allocate(dma_session_t *s, size_t bytes, size_t alignment,
                                      bool persistent, dma_buffer_t *out);
bool dma_session_lookup(dma_session_t *s, const void *cpu, size_t bytes,
                        dma_buffer_t *out, uint64_t *address);
bool dma_session_device_view(dma_session_t *s, uint64_t address, size_t bytes, void **cpu);
bool dma_session_begin(dma_session_t *s, void *cpu, size_t bytes,
                       dma_buffer_t *out, uint64_t *address);
bool dma_session_finish(dma_session_t *s, const dma_buffer_t *buffer, bool completed);
/* A correlated error was consumed and its queue fenced against submission.
 * Keep this exact transfer inaccessible until stop and drain. A missing
 * completion or an unbounded fault still requires dma_session_finish(false). */
bool dma_session_retain_rejected(dma_session_t *s, const dma_buffer_t *buffer);
/* Escalate only against the exact retained handle in its original session. */
bool dma_session_isolate_retained(dma_session_t *s, const dma_buffer_t *buffer);
bool dma_session_release(dma_session_t *s, mapping_handle_t handle);
#endif
