/* Exercise the production registry through its public interface in a fresh
 * process per case. Failure messages are also witnesses for mutation tests. */
#include "../kernel/src/drivers/device_registry.h"

#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expression) do { \
    if (!(expression)) { \
        fprintf(stderr, "check failed: %s\n", #expression); \
        exit(97); \
    } \
} while (0)

static const device_instance_t *get(uint32_t id)
{
    const device_instance_t *d = device_registry_find(id);
    CHECK(d && d->id == id && d->generation);
    return d;
}

static void start(uint32_t id)
{
    CHECK(device_registry_begin(id));
    CHECK(device_registry_finish(id, true));
    CHECK(get(id)->state == DEVICE_READY && get(id)->reason == DEVICE_NONE);
}

static void states(void)
{
    CHECK(!device_registry_frozen() && !device_registry_count());
    CHECK(!device_registry_add(0) && !device_registry_add(DEVICE_MISSING_ID));
    CHECK(!device_registry_at(0) && !device_registry_find(1));
    CHECK(!device_registry_begin(1) && !device_registry_finish(1, false));
    CHECK(!device_registry_request(1, DEVICE_IO, 5, 1));
    CHECK(!device_registry_depend(1, 2));
    CHECK(device_registry_add(1) && !device_registry_add(1));
    CHECK(device_registry_count() == 1 && get(1) == device_registry_at(0));
    CHECK(get(1)->state == DEVICE_FOUND && get(1)->reason == DEVICE_NONE);
    CHECK(!device_registry_finish(1, true));
    CHECK(!device_registry_refuse(1, DEVICE_NONE));
    CHECK(!device_registry_refuse(1, DEVICE_RESOURCE_BUSY));
    CHECK(device_registry_begin(1));
    CHECK(get(1)->state == DEVICE_STARTING && !get(1)->claimed && !get(1)->owner);
    CHECK(!device_registry_begin(1) && !device_registry_refuse(1, DEVICE_NO_DRIVER));
    CHECK(!device_registry_request(1, DEVICE_IO, 1, 1));
    CHECK(!device_registry_depend(1, 2));
    CHECK(!device_registry_freeze() && !device_registry_frozen());
    CHECK(device_registry_finish(1, true) && !device_registry_finish(1, false));
    CHECK(!device_registry_begin(1));
    CHECK(device_registry_add(2) && device_registry_refuse(2, DEVICE_DRIVER_BUSY));
    CHECK(!device_registry_refuse(2, DEVICE_NO_DRIVER));
    CHECK(get(2)->state == DEVICE_REFUSED && get(2)->reason == DEVICE_DRIVER_BUSY);
    CHECK(!device_registry_begin(2) && !device_registry_finish(2, true));
    CHECK(!strcmp(device_state_name(DEVICE_READY), "ready"));
    CHECK(!strcmp(device_reason_name(DEVICE_DEPENDENCY_CYCLE), "dependency_cycle"));
    CHECK(!strcmp(device_resource_name(DEVICE_GSI), "gsi"));
    CHECK(!strcmp(device_state_name(99), "invalid"));
    CHECK(!strcmp(device_reason_name(99), "invalid"));
    CHECK(!strcmp(device_resource_name(99), "invalid"));
    CHECK(device_registry_freeze() && device_registry_frozen());
    CHECK(!device_registry_add(3));
}

static void exclusive(void)
{
    /* Two requests collide at exactly one byte. The losing request starts
     * with a free interval. That interval must remain free for a third driver. */
    for (unsigned i = 1; i <= 6; ++i)
        CHECK(device_registry_add(i));
    CHECK(device_registry_request(1, DEVICE_MMIO, 0x1000, 0x1000));
    CHECK(device_registry_request(1, DEVICE_VECTOR, 64, 1));
    CHECK(device_registry_request(2, DEVICE_IO, 0x3f8, 8));
    CHECK(device_registry_request(2, DEVICE_MMIO, 0x1fff, 0x1001));
    CHECK(device_registry_request(3, DEVICE_IO, 0x3f8, 8));
    CHECK(device_registry_request(3, DEVICE_MMIO, 0x2000, 0x1000));
    CHECK(device_registry_request(4, DEVICE_MMIO, 0x0fff, 2));
    CHECK(device_registry_request(5, DEVICE_MMIO, 0x0fff, 0x1002));
    CHECK(device_registry_request(6, DEVICE_MMIO, 0x1500, 1));
    CHECK(device_registry_begin(1));
    CHECK(get(1)->claimed && get(1)->owner == 1 && get(1)->resource_count == 2);
    CHECK(!device_registry_begin(2));
    CHECK(get(2)->reason == DEVICE_RESOURCE_BUSY && get(2)->owner == 1);
    CHECK(!get(2)->claimed && get(2)->state == DEVICE_REFUSED);
    start(3);
    CHECK(get(3)->claimed && get(3)->owner == 3);
    CHECK(device_registry_finish(1, true));
    for (unsigned i = 4; i <= 6; ++i) {
        CHECK(!device_registry_begin(i));
        CHECK(get(i)->owner == 1 && !get(i)->claimed);
    }
    CHECK(!device_registry_begin(2));
    CHECK(device_registry_freeze());
}

static void failed(void)
{
    for (unsigned i = 1; i <= 4; ++i)
        CHECK(device_registry_add(i));
    CHECK(device_registry_request(1, DEVICE_MMIO, 0x12340000, 0x2000));
    CHECK(device_registry_request(1, DEVICE_VECTOR, 64, 1));
    CHECK(device_registry_request(2, DEVICE_VECTOR, 64, 1));
    CHECK(device_registry_request(3, DEVICE_MMIO, 0x12340000, 0x2000));
    CHECK(device_registry_depend(4, 1));
    CHECK(device_registry_begin(1) && device_registry_finish(1, false));
    CHECK(get(1)->state == DEVICE_FAILED && get(1)->reason == DEVICE_START_FAILED);
    CHECK(get(1)->claimed && get(1)->owner == 1);
    CHECK(!device_registry_begin(1) && !device_registry_finish(1, true));
    CHECK(!device_registry_begin(2) && !device_registry_begin(3));
    CHECK(get(2)->owner == 1 && get(3)->owner == 1);
    CHECK(!device_registry_begin(4));
    CHECK(get(4)->state == DEVICE_WAITING && get(4)->reason == DEVICE_SUPPLIER_FAILED);
    CHECK(get(4)->supplier == 1);
    CHECK(device_registry_freeze());
}

static void intervals(void)
{
    for (unsigned i = 1; i <= 4; ++i) {
        CHECK(device_registry_add(i));
        CHECK(device_registry_request(i, (device_resource_kind_t)(i-1), 64, 2));
        CHECK(device_registry_request(i, (device_resource_kind_t)(i-1), 64, 2));
        CHECK(get(i)->resource_count == 1);
        start(i);
    }
    const uint64_t top = UINT64_C(1) << 48;
    CHECK(device_registry_add(5));
    CHECK(device_registry_request(5, DEVICE_VECTOR, 32, 1));
    CHECK(device_registry_request(5, DEVICE_VECTOR, 255, 1));
    CHECK(device_registry_request(5, DEVICE_GSI, 0, 1));
    CHECK(device_registry_request(5, DEVICE_GSI, UINT32_MAX, 1));
    CHECK(device_registry_request(5, DEVICE_IO, UINT16_MAX, 1));
    CHECK(device_registry_request(5, DEVICE_MMIO, top - 4096, 4096));
    start(5);

    const device_resource_t bad[] = {
        {DEVICE_VECTOR, 31, 1}, {DEVICE_VECTOR, 255, 2}, {DEVICE_VECTOR, 256, 1},
        {DEVICE_GSI, UINT32_MAX, 2}, {DEVICE_IO, UINT16_MAX, 2},
        {DEVICE_MMIO, top, 1}, {DEVICE_MMIO, top - 1, 2}, {DEVICE_MMIO, 1, UINT64_MAX},
        {DEVICE_MMIO, UINT64_MAX, 1}, {DEVICE_MMIO, 0, 0}, {99, 0, 1}
    };
    for (unsigned i = 0; i < sizeof(bad)/sizeof(bad[0]); ++i) {
        unsigned id = 6 + i;
        CHECK(device_registry_add(id));
        CHECK(!device_registry_request(id, bad[i].kind, bad[i].first, bad[i].bytes));
        CHECK(!device_registry_begin(id) && get(id)->reason == DEVICE_INVALID_RESOURCE);
    }
    CHECK(device_registry_add(42) && device_registry_request(42, DEVICE_IO, 100, 10));
    CHECK(!device_registry_request(42, DEVICE_IO, 105, 9));
    CHECK(!device_registry_begin(42) && !get(42)->claimed);
    CHECK(device_registry_freeze());
}

static void delayed(void)
{
    CHECK(device_registry_add(1) && device_registry_add(2));
    CHECK(device_registry_request(1, DEVICE_IO, 0x20, 2));
    CHECK(device_registry_depend(1, 3) && device_registry_depend(1, 3));
    CHECK(get(1)->dependency_count == 1 && get(1)->dependencies[0] == 3);
    CHECK(device_registry_depend(2, 3));
    CHECK(!device_registry_begin(1));
    CHECK(get(1)->reason == DEVICE_MISSING_SUPPLIER && get(1)->supplier == 3);
    CHECK(!get(1)->claimed && !get(1)->owner);
    CHECK(device_registry_add(3));
    device_registry_refresh();
    CHECK(get(1)->reason == DEVICE_SUPPLIER_PENDING && get(2)->state == DEVICE_WAITING);
    CHECK(device_registry_begin(3));
    CHECK(!device_registry_begin(1));
    CHECK(get(1)->reason == DEVICE_SUPPLIER_PENDING);
    CHECK(device_registry_finish(3, true));
    start(1); /* Direct retry without a global refresh. */
    CHECK(get(1)->claimed && !get(1)->supplier);
    device_registry_refresh();
    CHECK(get(2)->state == DEVICE_FOUND && !get(2)->supplier);
    start(2);
    CHECK(device_registry_add(4) && device_registry_depend(4, DEVICE_MISSING_ID));
    CHECK(device_registry_add(5) && !device_registry_depend(5, 0));
    CHECK(get(5)->reason == DEVICE_INVALID_DEPENDENCY && !device_registry_begin(5));
    CHECK(device_registry_freeze());
    CHECK(get(4)->state == DEVICE_WAITING && get(4)->reason == DEVICE_MISSING_SUPPLIER);
    CHECK(get(4)->supplier == DEVICE_MISSING_ID);
}

static void late_cycle(void)
{
    CHECK(device_registry_add(1) && device_registry_depend(1, 2));
    CHECK(!device_registry_begin(1));
    CHECK(device_registry_add(2) && device_registry_depend(2, 3));
    CHECK(!device_registry_begin(2));
    CHECK(device_registry_add(3) && device_registry_depend(3, 2));
    CHECK(!device_registry_begin(1));
    CHECK(get(2)->reason == DEVICE_DEPENDENCY_CYCLE && get(3)->reason == DEVICE_DEPENDENCY_CYCLE);
    CHECK(get(1)->reason == DEVICE_SUPPLIER_FAILED && get(1)->supplier == 2);
    CHECK(device_registry_add(4));
    start(4);
    CHECK(device_registry_freeze());
}

static void all_graphs(void)
{
    /* Every directed graph on three vertices, including self-loops. Use
     * transitive closure, independently of the registry's traversal. */
    bool cycle[1537] = {0}, blocked[1537] = {0};
    for (unsigned mask = 0; mask < 512; ++mask) {
        unsigned base = mask * 3 + 1;
        bool path[3][3];
        for (unsigned i = 0; i < 3; ++i) {
            CHECK(device_registry_add(base + i));
            for (unsigned j = 0; j < 3; ++j) {
                path[i][j] = mask & (1u << (3*i+j));
                if (path[i][j])
                    CHECK(device_registry_depend(base + i, base + j));
            }
        }
        for (unsigned k = 0; k < 3; ++k)
            for (unsigned i = 0; i < 3; ++i)
                for (unsigned j = 0; j < 3; ++j)
                    path[i][j] |= path[i][k] && path[k][j];
        for (unsigned i = 0; i < 3; ++i) {
            cycle[base + i] = path[i][i];
            for (unsigned j = 0; j < 3; ++j)
                blocked[base + i] |= path[i][j] && path[j][j];
        }
    }
    device_registry_refresh();
    for (unsigned id = 1; id <= 1536; ++id)
        CHECK((get(id)->reason == DEVICE_DEPENDENCY_CYCLE) == cycle[id]);
    for (unsigned pass = 0; pass < 3; ++pass)
        for (unsigned id = 1; id <= 1536; ++id)
            if (!blocked[id] && get(id)->state != DEVICE_READY && device_registry_begin(id))
                CHECK(device_registry_finish(id, true));
    CHECK(device_registry_freeze());
    for (unsigned id = 1; id <= 1536; ++id) {
        device_state_t expected = cycle[id] ? DEVICE_REFUSED :
                                  blocked[id] ? DEVICE_WAITING : DEVICE_READY;
        CHECK(get(id)->state == expected);
    }
}

static void depth(void)
{
    for (unsigned i = 1; i <= DEVICE_REGISTRY_LIMIT; ++i) {
        CHECK(device_registry_add(i));
        CHECK(device_registry_depend(i, i == DEVICE_REGISTRY_LIMIT ? 1 : i + 1));
    }
    CHECK(device_registry_freeze());
    for (unsigned i = 1; i <= DEVICE_REGISTRY_LIMIT; ++i)
        CHECK(get(i)->reason == DEVICE_DEPENDENCY_CYCLE);
}

static void capacity(void)
{
    for (unsigned i = 0; i < 256; ++i) {
        CHECK(device_registry_add(DEVICE_ACPI_ID(i)));
        CHECK(device_registry_add(DEVICE_ECAM_ID(i)));
    }
    for (unsigned i = 0; i < 1024; ++i)
        CHECK(device_registry_add(DEVICE_PCI_ID(i)));
    CHECK(device_registry_add(DEVICE_IRQ_RUNTIME_ID));
    CHECK(device_registry_count() == 1537 && !device_registry_add(1));
    CHECK(!device_registry_at(1537) && !device_registry_at(UINT32_MAX));
    for (unsigned i = 0; i < 1537; ++i) {
        const device_instance_t *d = device_registry_at(i);
        CHECK(d && d->generation == i + 1 && get(d->id) == d);
    }
    unsigned a = DEVICE_ACPI_ID(0), b = DEVICE_ACPI_ID(1);
    for (unsigned i = 0; i < DEVICE_RESOURCE_LIMIT; ++i)
        CHECK(device_registry_request(a, DEVICE_IO, i, 1));
    CHECK(device_registry_request(a, DEVICE_IO, 0, 1));
    CHECK(!device_registry_request(a, DEVICE_IO, DEVICE_RESOURCE_LIMIT, 1));
    for (unsigned i = 0; i < DEVICE_DEPENDENCY_LIMIT; ++i)
        CHECK(device_registry_depend(b, DEVICE_PCI_ID(i)));
    CHECK(device_registry_depend(b, DEVICE_PCI_ID(0)));
    CHECK(!device_registry_depend(b, DEVICE_ECAM_ID(0)));
    CHECK(!device_registry_begin(a) && !device_registry_begin(b));
    CHECK(get(a)->reason == DEVICE_CAPACITY && get(b)->reason == DEVICE_CAPACITY);
    start(DEVICE_IRQ_RUNTIME_ID);
    CHECK(device_registry_freeze());
}

static void *reader(void *unused)
{
    (void)unused;
    while (!device_registry_frozen())
        sched_yield();
    for (unsigned pass = 0; pass < 512; ++pass) {
        CHECK(device_registry_count() == 3 && !device_registry_at(3));
        CHECK(get(10)->claimed && get(10)->owner == 10 && get(10)->state == DEVICE_READY);
        CHECK(get(20)->reason == DEVICE_RESOURCE_BUSY && get(20)->owner == 10);
        CHECK(get(30)->state == DEVICE_FOUND && get(30)->generation == 3);
        CHECK(device_registry_at(2) == get(30));
    }
    return NULL;
}

static void publication(void)
{
    pthread_t readers[4];
    for (unsigned i = 0; i < 4; ++i)
        CHECK(pthread_create(&readers[i], NULL, reader, NULL) == 0);
    CHECK(device_registry_add(10) && device_registry_add(20) && device_registry_add(30));
    CHECK(device_registry_request(10, DEVICE_IO, 10, 1));
    CHECK(device_registry_request(20, DEVICE_IO, 10, 1));
    start(10);
    CHECK(!device_registry_begin(20));
    CHECK(device_registry_freeze());
    CHECK(!device_registry_freeze() && !device_registry_add(40));
    CHECK(!device_registry_request(30, DEVICE_IO, 10, 1));
    CHECK(!device_registry_depend(30, 20) && !device_registry_refuse(30, DEVICE_NO_DRIVER));
    CHECK(!device_registry_begin(30) && !device_registry_finish(10, false));
    device_registry_refresh();
    for (unsigned i = 0; i < 4; ++i)
        CHECK(pthread_join(readers[i], NULL) == 0);
}

int main(int argc, char **argv)
{
    const struct { const char *name; void (*test)(void); } cases[] = {
        {"states", states}, {"exclusive", exclusive}, {"failed", failed},
        {"intervals", intervals}, {"delayed", delayed}, {"late-cycle", late_cycle},
        {"graphs", all_graphs}, {"depth", depth}, {"capacity", capacity},
        {"publication", publication}
    };
    CHECK(argc == 2);
    for (unsigned i = 0; i < sizeof(cases)/sizeof(cases[0]); ++i) {
        if (!strcmp(argv[1], cases[i].name)) {
            cases[i].test();
            printf("PASS %s\n", cases[i].name);
            return 0;
        }
    }
    return 2;
}
