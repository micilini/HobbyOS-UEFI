/* The actual boot model publishes the bytes consumed by the independent layout reader. */
#define main topology_boot_checks
#include "cpu-topology-boot-host.c"
#undef main

static void save_bytes(const char *directory, const char *name, const void *data, size_t size)
{
    char path[1024];
    int length = snprintf(path, sizeof(path), "%s/%s.bin", directory, name);
    assert(length > 0 && (size_t)length < sizeof(path));
    FILE *stream = fopen(path, "wb");
    assert(stream && fwrite(data, 1, size, stream) == size && fclose(stream) == 0);
}

int main(int argc, char **argv)
{
    assert(argc == 2 && topology_boot_checks() == 0);
    save_bytes(argv[1], "g_cpu_topology", &g_cpu_topology, sizeof(g_cpu_topology));
    save_bytes(argv[1], "g_cpus", g_cpus, sizeof(g_cpus));
    save_bytes(argv[1], "g_cpu_count", &g_cpu_count, sizeof(g_cpu_count));
    puts("CPU_TOPOLOGY_READBACK_HOST PASS actual-published-storage=1");
    return 0;
}
