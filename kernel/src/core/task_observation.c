#include "task_observation.h"
#include <stddef.h>

static void failure(task_observation_result_t *result, task_observation_status_t status,
    task_observation_stage_t stage, task_handle_t task)
{
    result->status = status;
    if (result->first_status == TASK_OBSERVE_OK) {
        result->first_status = status;
        result->first_stage = stage;
        result->first_task = task;
    }
}

static bool transient(task_observation_status_t status)
{
    return status == TASK_OBSERVE_CHANGED || status == TASK_OBSERVE_BUSY;
}

static bool overlap(const void *a, size_t a_bytes, const void *b, size_t b_bytes)
{
    uintptr_t x = (uintptr_t)a, y = (uintptr_t)b;
    if (UINTPTR_MAX - x < a_bytes || UINTPTR_MAX - y < b_bytes) return true;
    return a_bytes && b_bytes && x < y + b_bytes && y < x + a_bytes;
}

task_observation_result_t task_observation_collect_at_cut(const task_observation_source_t *source,
    const task_observation_boundary_t *boundary,
    task_registry_reference_t *references, task_observation_row_t *rows,
    uint32_t workspace, task_snapshot_t *out, uint32_t capacity, uint32_t offset)
{
    task_observation_result_t result = {0};
    if (!source || !source->copy || !source->validate || !source->sample ||
        (boundary && (!boundary->begin || !boundary->end)) ||
        (capacity && (!out || !references || !rows))) {
        failure(&result, TASK_OBSERVE_INVALID, TASK_OBSERVE_CAPTURE, TASK_HANDLE_INVALID);
        return result;
    }
    if (capacity > workspace || workspace > TASK_OBSERVATION_CAPACITY) {
        failure(&result, TASK_OBSERVE_CAPACITY, TASK_OBSERVE_CAPTURE, TASK_HANDLE_INVALID);
        return result;
    }
    if (overlap(out, capacity * sizeof(*out), rows, capacity * sizeof(*rows)) ||
        overlap(out, capacity * sizeof(*out), references, capacity * sizeof(*references)) ||
        overlap(rows, capacity * sizeof(*rows), references, capacity * sizeof(*references))) {
        failure(&result, TASK_OBSERVE_INVALID, TASK_OBSERVE_CAPTURE, TASK_HANDLE_INVALID);
        return result;
    }
    for (uint32_t attempt = 0; attempt < TASK_OBSERVATION_ATTEMPTS; ++attempt) {
        result.attempts = attempt + 1;
        result.status = TASK_OBSERVE_OK;
        task_registry_capture_t membership = {0};
        task_registry_result_t registry = task_registry_capture(references, capacity, offset, &membership);
        if (registry==TASK_REGISTRY_STALE || registry==TASK_REGISTRY_BUSY) {
            failure(&result,registry==TASK_REGISTRY_STALE ? TASK_OBSERVE_CHANGED :
                    TASK_OBSERVE_BUSY,TASK_OBSERVE_CAPTURE,TASK_HANDLE_INVALID);
            continue;
        }
        if (registry != TASK_REGISTRY_OK) {
            failure(&result, registry == TASK_REGISTRY_CAPACITY ? TASK_OBSERVE_CAPACITY :
                    TASK_OBSERVE_REGISTRY, TASK_OBSERVE_CAPTURE, TASK_HANDLE_INVALID);
            return result;
        }
        bool active=false;
        if (boundary && membership.count) {
            task_observation_status_t status=boundary->begin(references,membership.count,boundary->context);
            if (status!=TASK_OBSERVE_OK)
                failure(&result,status,TASK_OBSERVE_CAPTURE,TASK_HANDLE_INVALID);
            else active=true;
        }
        for (uint32_t i = 0; i < membership.count && result.status == TASK_OBSERVE_OK; ++i) {
            task_observation_status_t status = source->copy(&references[i], &rows[i], source->context);
            if (status != TASK_OBSERVE_OK)
                failure(&result, status, TASK_OBSERVE_COPY, references[i].handle);
            else if (rows[i].value.id != references[i].handle.id ||
                     rows[i].value.lifecycle_generation != references[i].handle.lifecycle_generation ||
                     rows[i].value.schema != TASK_SNAPSHOT_SCHEMA)
                failure(&result, TASK_OBSERVE_INVALID, TASK_OBSERVE_COPY, references[i].handle);
        }
        uint64_t sample = 0;
        if (result.status == TASK_OBSERVE_OK) {
            sample = source->sample(source->context);
            if (!sample || sample == UINT64_MAX)
                failure(&result, TASK_OBSERVE_CLOCK, TASK_OBSERVE_SAMPLE, TASK_HANDLE_INVALID);
        }
        for (uint32_t i = 0; i < membership.count && result.status == TASK_OBSERVE_OK; ++i) {
            task_observation_status_t status = source->validate(&references[i], &rows[i], source->context);
            if (status != TASK_OBSERVE_OK)
                failure(&result, status, TASK_OBSERVE_VALIDATE, references[i].handle);
        }
        if (result.status == TASK_OBSERVE_OK) {
            registry = task_registry_validate(&membership);
            if (registry != TASK_REGISTRY_OK)
                failure(&result, registry == TASK_REGISTRY_STALE ? TASK_OBSERVE_CHANGED :
                        TASK_OBSERVE_REGISTRY, TASK_OBSERVE_MEMBERSHIP, TASK_HANDLE_INVALID);
        }
        for (uint32_t i = 0; i < membership.count && result.status == TASK_OBSERVE_OK; ++i) {
            if (rows[i].has_interval && scheduler_accounting_project_interval(&rows[i].interval,
                references[i].handle, sample, &rows[i].value.runtime_ns_total) != SCHED_ACCOUNT_OK)
                failure(&result, TASK_OBSERVE_ACCOUNTING, TASK_OBSERVE_PROJECT, references[i].handle);
        }
        bool release_failed = false;
        if (active) {
            task_observation_status_t status=boundary->end(boundary->context);
            if (status!=TASK_OBSERVE_OK) {
                failure(&result,status,TASK_OBSERVE_RELEASE,TASK_HANDLE_INVALID);
                release_failed=true;
            }
        }
        for (uint32_t i = 0; i < membership.count; ++i) {
            task_handle_t handle = references[i].handle;
            if (task_registry_put(&references[i]) != TASK_REGISTRY_OK) {
                failure(&result, TASK_OBSERVE_REGISTRY, TASK_OBSERVE_RELEASE, handle);
                release_failed = true;
            }
        }
        if (release_failed) return result;
        if (result.status == TASK_OBSERVE_OK) {
            for (uint32_t i = 0; i < membership.count; ++i) out[i] = rows[i].value;
            result.registry = membership;
            result.sample_ns = sample;
            return result;
        }
        if (!transient(result.status)) return result;
    }
    result.status = TASK_OBSERVE_EXHAUSTED;
    return result;
}

task_observation_result_t task_observation_collect(const task_observation_source_t *source,
    task_registry_reference_t *references, task_observation_row_t *rows,
    uint32_t workspace, task_snapshot_t *out, uint32_t capacity, uint32_t offset)
{
    return task_observation_collect_at_cut(source,NULL,references,rows,workspace,out,capacity,offset);
}
