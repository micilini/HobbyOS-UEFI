#ifndef IMAGE_WALK_H
#define IMAGE_WALK_H
#include "image_permissions.h"
#include "paging_entry.h"
#include "mapping_core.h"
#include "stack_map.h"

#define IMAGE_WALK_TABLES 8192u
#define IMAGE_SNAPSHOT_ATTEMPTS 4u
typedef enum {
    IMAGE_SNAPSHOT_OK, IMAGE_SNAPSHOT_TRANSIENT, IMAGE_SNAPSHOT_VIOLATION,
    IMAGE_SNAPSHOT_INVALID, IMAGE_SNAPSHOT_CAPACITY, IMAGE_SNAPSHOT_CALLBACK,
    IMAGE_SNAPSHOT_EXHAUSTED
} image_snapshot_status_t;
typedef enum {
    IMAGE_STAGE_INPUT, IMAGE_STAGE_ROOT, IMAGE_STAGE_OWNERS, IMAGE_STAGE_PLAN,
    IMAGE_STAGE_TABLE, IMAGE_STAGE_LEAF, IMAGE_STAGE_COVERAGE, IMAGE_STAGE_FINAL,
    IMAGE_STAGE_WORKSPACE
} image_snapshot_stage_t;
typedef enum {
    IMAGE_REASON_NONE, IMAGE_REASON_ARGUMENT, IMAGE_REASON_NOT_READY,
    IMAGE_REASON_ROOT, IMAGE_REASON_BUSY, IMAGE_REASON_EPOCH_ACTIVE,
    IMAGE_REASON_EPOCH_CHANGED, IMAGE_REASON_OWNER_ACTIVE, IMAGE_REASON_OWNER_CHANGED,
    IMAGE_REASON_OWNER_INVALID, IMAGE_REASON_OWNER_OVERLAP, IMAGE_REASON_TABLE_LIMIT,
    IMAGE_REASON_TABLE_ADDRESS, IMAGE_REASON_TABLE_CYCLE, IMAGE_REASON_TABLE_MISSING,
    IMAGE_REASON_ENTRY, IMAGE_REASON_PATH, IMAGE_REASON_PERMISSIONS,
    IMAGE_REASON_STACK_MAPPING, IMAGE_REASON_COVERAGE, IMAGE_REASON_CALLBACK
} image_snapshot_reason_t;
typedef struct {
    uint64_t root,expected_root,epoch_before,epoch_after;
    uint64_t generation,sequence_before,sequence_after,address,physical,flags;
    uint64_t other_generation,other_sequence_before,other_sequence_after;
    uint32_t slot,other_slot,level;
    image_snapshot_status_t status;
    image_snapshot_stage_t stage;
    image_snapshot_reason_t reason,consistency;
    bool epoch_sensitive;
} image_snapshot_diagnostic_t;
typedef struct {
    image_snapshot_diagnostic_t first,last;
    image_snapshot_status_t status;
    unsigned attempts;
} image_snapshot_report_t;
typedef struct {
    uint64_t address,physical,bytes,flags;
    unsigned shift;
    bool writable,nx;
} image_leaf_run_t;
typedef bool (*image_leaf_consumer_t)(void *,const image_leaf_run_t *);
typedef bool (*image_owner_consumer_t)(void *,const stack_owner_view_t *);
typedef const PageTable *(*image_table_reader_t)(void *,uint64_t,unsigned);
typedef struct {
    uint64_t root,tables,leaves,bytes,writable_bytes,executable_bytes,rwx_bytes;
    uint64_t image_bytes,direct_bytes,managed_bytes,scratch_bytes,stack_bytes;
    bool nx,complete;
} image_walk_result_t;
typedef struct {
    uint64_t frames[IMAGE_WALK_TABLES];
    uint64_t stack_sequences[STACK_OWNER_COUNT];
    stack_owner_view_t owners[STACK_OWNER_COUNT];
    uint8_t levels[IMAGE_WALK_TABLES],active[IMAGE_WALK_TABLES];
    unsigned count,visits;
    image_leaf_run_t pending;
} image_walk_workspace_t;
typedef struct {
    const image_permissions_t *permissions;
    const ram_map_plan_t *ram;
    const stack_layout_t *stacks;
    ram_extent_t scratch[2];
    image_table_reader_t table;
    image_leaf_consumer_t consume;
    image_owner_consumer_t owner_consume;
    void *context;
} image_walk_inputs_t;

bool image_walk_main(const image_walk_inputs_t *inputs,uint64_t root,
                     image_walk_workspace_t *workspace,image_walk_result_t *out);
image_snapshot_status_t image_walk_observe(const image_walk_inputs_t *inputs,uint64_t root,
    image_walk_workspace_t *workspace,image_walk_result_t *out,image_snapshot_diagnostic_t *diagnostic);
typedef image_snapshot_status_t (*image_snapshot_attempt_t)(void *,image_walk_result_t *,image_snapshot_diagnostic_t *);
typedef bool (*image_snapshot_progress_t)(void *);
/* No callbacks may escape an attempt supplied to this bounded collector. */
image_snapshot_status_t image_snapshot_bounded(image_walk_result_t *out,image_snapshot_report_t *report,
    image_snapshot_attempt_t attempt,image_snapshot_progress_t progress,void *context);
image_snapshot_status_t paging_image_observe(image_walk_result_t *out,image_leaf_consumer_t consume,
    image_owner_consumer_t owners,void *context,image_snapshot_diagnostic_t *diagnostic);
image_snapshot_status_t paging_image_collect(image_walk_result_t *out,image_snapshot_report_t *report);
/* Single attempt. Callbacks are provisional until final successful closure.
 * A failed collection must be discarded in full; never retry its callbacks. */
bool paging_image_snapshot(image_walk_result_t *out,image_leaf_consumer_t consume,void *context);
bool paging_image_snapshot_owners(image_walk_result_t *out,image_leaf_consumer_t consume,
                                 image_owner_consumer_t owners,void *context);
bool paging_image_target(uint64_t linked,uint64_t bytes,image_role_t role,
                         uint64_t *physical,uint64_t *direct,bool *nx);
const image_permissions_t *paging_image_plan(void);
bool paging_image_boot_check(const char *stage);
#endif
