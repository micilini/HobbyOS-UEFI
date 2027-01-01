/* The generator gives each handle its rank in the expected order. The
 * observation cut must keep a reference to the original position. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../kernel/src/core/task_observation_cut.h"

#define CHECK(expr, reason) do { \
    if (!(expr)) { fprintf(stderr, "CUT_ORDER_FAIL %s\n", reason); exit(1); } \
} while (0)

enum { CAPACITY = TASK_OBSERVATION_CAPACITY };
_Static_assert(CAPACITY == 3584, "cover every CPU and task slot");
static task_observation_cut_t cut;
static task_t tasks[CAPACITY];
static task_registry_reference_t refs[CAPACITY], original[CAPACITY];
static unsigned ranks[CAPACITY], positions[CAPACITY], fills, cases, refused;
static uint32_t seed = 0x9742c013u;

#ifdef CUT_ORDER_PROBES
extern unsigned comparisons, sifts, depth;
static unsigned height(unsigned n)
{
    unsigned h = 0;
    while (n > 1) {
        n >>= 1;
        ++h;
    }
    return h;
}
#endif

static task_handle_t handle(unsigned rank)
{
    /* Adjacent ranks can share an ID and both low generation words.
     * The upper words also distinguish IDs with identical low words. */
    if (rank == CAPACITY - 1)
        return (task_handle_t){UINT64_MAX, UINT64_MAX};
    return (task_handle_t){((uint64_t)(rank / 2) << 32) | 1,
                           ((uint64_t)(rank % 2) << 32) | 1};
}

static bool same(task_handle_t a, task_handle_t b)
{
    return a.id == b.id && a.lifecycle_generation == b.lifecycle_generation;
}

static void configure(unsigned n)
{
    for (unsigned i = 0; i < n; ++i) {
        task_handle_t key = handle(ranks[i]);
        positions[ranks[i]] = i;
        tasks[i].id = key.id;
        tasks[i].lifecycle_generation = key.lifecycle_generation;
        refs[i] = (task_registry_reference_t){&tasks[i], key};
    }
}

static task_observation_status_t fill(task_observation_row_t *dst, void *context)
{
    task_registry_reference_t *r = context;
    unsigned i = (unsigned)(r - refs);
    ++fills;
    *dst = (task_observation_row_t){.value = {
        .schema = TASK_SNAPSHOT_SCHEMA, .id = r->handle.id,
        .lifecycle_generation = r->handle.lifecycle_generation,
        .runtime_ns_total = 700 + i
    }};
    return TASK_OBSERVE_OK;
}

static void valid(unsigned n)
{
    configure(n);
    memcpy(original, refs, n * sizeof(*refs));
    for (unsigned i = 0; i < n; ++i)
        cut.saved[i].ready = 1;
    uint64_t previous = cut.sequence, epoch = 0;
#ifdef CUT_ORDER_PROBES
    comparisons = sifts = depth = 0;
#endif
    CHECK(task_observation_cut_prepare(&cut, refs, n, &epoch) == TASK_OBSERVE_OK, "prepare");
    CHECK(epoch == previous + 1 && !cut.active && cut.busy && !cut.users &&
          cut.count == n && !cut.sample_ns, "prepare_state");
    CHECK(!memcmp(original, refs, n * sizeof(*refs)), "immutable_references");
#ifdef CUT_ORDER_PROBES
    bool sorted = true;
    for (unsigned i = 0; i < n; ++i)
        if (ranks[i] != i) sorted = false;
    if (sorted)
        CHECK(!sifts && !depth && comparisons == n - 1, "fast_path");
    else {
        unsigned h = height(n);
        CHECK(sifts && sifts <= n / 2 + n - 1 && depth <= h, "heap_depth");
        CHECK(comparisons <= 2 * (n - 1) + 2 * h * sifts, "sort_comparisons");
    }
#endif
    for (unsigned i = 0; i < n; ++i) {
        CHECK(same(cut.members[i].handle, handle(i)), "order");
        CHECK(cut.members[i].index == positions[i], "source_index");
        CHECK(!cut.saved[i].ready, "stale_row");
    }
    CHECK(task_observation_cut_activate(&cut, epoch, epoch + 100) == TASK_OBSERVE_OK,
          "activate");
    fills = 0;
    for (unsigned i = n; i-- > 0;) {
#ifdef CUT_ORDER_PROBES
        comparisons = 0;
#endif
        CHECK(task_observation_cut_preserve(&cut, refs[i].handle, fill, &refs[i]) ==
              TASK_OBSERVE_OK, "preserve");
#ifdef CUT_ORDER_PROBES
        CHECK(comparisons && comparisons <= height(n) + 1, "lookup_bound");
#endif
        CHECK(cut.saved[i].ready && cut.saved[i].row.value.runtime_ns_total == i + 700,
              "preserve_index");
    }
    CHECK(fills == n, "fill_count");
    for (unsigned i = 0; i < n; ++i) {
        task_observation_row_t row;
        task_handle_t key = handle(i);
        CHECK(task_observation_cut_read(&cut, epoch, key, &row) == TASK_OBSERVE_OK &&
              row.revision == epoch && row.value.schema == TASK_SNAPSHOT_SCHEMA &&
              row.value.id == key.id && row.value.lifecycle_generation == key.lifecycle_generation &&
              row.value.runtime_ns_total == 700 + positions[i], "read_index");
    }
    CHECK(task_observation_cut_finish(&cut, epoch) == TASK_OBSERVE_OK &&
          !cut.active && !cut.busy && !cut.users, "finish");
    ++cases;
}

static void reject(uint32_t n, task_observation_status_t status, const char *reason)
{
    uint64_t previous = cut.sequence, epoch = UINT64_MAX;
    CHECK(task_observation_cut_prepare(&cut, refs, n, &epoch) == status, reason);
    CHECK(epoch == UINT64_MAX && cut.sequence == previous && !cut.busy &&
          !cut.active && !cut.users, "refusal_state");
    ++refused;
}

static void swap(unsigned i, unsigned j)
{
    unsigned tmp = ranks[i];
    ranks[i] = ranks[j];
    ranks[j] = tmp;
}

static void permute(unsigned first, unsigned n)
{
    if (first == n) {
        valid(n);
        return;
    }
    for (unsigned i = first; i < n; ++i) {
        swap(first, i);
        permute(first + 1, n);
        swap(first, i);
    }
}

static void malformed(void)
{
    reject(0, TASK_OBSERVE_INVALID, "empty");
    reject(CAPACITY + 1u, TASK_OBSERVE_CAPACITY, "capacity");
    reject(UINT32_MAX, TASK_OBSERVE_CAPACITY, "maximum_count");
    configure(CAPACITY);
    refs[1].handle = refs[0].handle;
    reject(2, TASK_OBSERVE_INVALID, "adjacent_duplicate");
    configure(CAPACITY);
    refs[CAPACITY - 1].handle = refs[0].handle;
    reject(CAPACITY, TASK_OBSERVE_INVALID, "distant_duplicate");
    configure(CAPACITY);
    refs[CAPACITY - 1].handle = refs[CAPACITY - 2].handle;
    reject(CAPACITY, TASK_OBSERVE_INVALID, "last_duplicate");
    for (unsigned i = 0; i < CAPACITY; ++i)
        refs[i].handle = handle(0);
    reject(CAPACITY, TASK_OBSERVE_INVALID, "all_duplicates");
    swap(0, 1);
    configure(CAPACITY);
    refs[CAPACITY - 1].handle.id = 0;
    reject(CAPACITY, TASK_OBSERVE_INVALID, "zero_id");
    configure(CAPACITY);
    refs[CAPACITY - 1].handle.lifecycle_generation = 0;
    reject(CAPACITY, TASK_OBSERVE_INVALID, "zero_life");
    configure(CAPACITY);
    refs[CAPACITY - 1].task = NULL;
    reject(CAPACITY, TASK_OBSERVE_INVALID, "null_reference");
    valid(CAPACITY);
}

int main(int argc, char **argv)
{
    CHECK(argc == 2, "argument");
    for (unsigned i = 0; i < CAPACITY; ++i)
        ranks[i] = i;
    if (!strcmp(argv[1], "malformed")) {
        malformed();
    } else if (!strcmp(argv[1], "permutations")) {
        for (unsigned n = 1; n <= 7; ++n)
            permute(0, n);
    } else {
        const unsigned sizes[] = {CAPACITY, CAPACITY - 1, 2049, 2048, 2047, 1025,
                                  1024, 1023, 257, 256, 255, 33, 32, 31, 3, 2, 1};
        for (unsigned t = 0; t < sizeof(sizes) / sizeof(*sizes); ++t) {
            unsigned n = sizes[t];
            for (unsigned i = 0; i < n; ++i)
                ranks[i] = i;
            if (!strcmp(argv[1], "inverted")) {
                for (unsigned i = 0; i < n / 2; ++i)
                    swap(i, n - i - 1);
            } else if (!strcmp(argv[1], "shuffled")) {
                for (unsigned i = n; i > 1; --i) {
                    seed = 1664525u * seed + 1013904223u;
                    swap(i - 1, seed % i);
                }
            } else CHECK(!strcmp(argv[1], "ordered"), "case");
            valid(n);
        }
    }
    printf("CUT_ORDER PASS case=%s capacity=%u accepted=%u refused=%u\n",
           argv[1], CAPACITY, cases, refused);
    return 0;
}
