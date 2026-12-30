/* Actual receiver, UART and shell. Only the final platform reset is a seam. */
#define main workload_previous_main
#include "serial-workload-control-host.c"
#undef main

static unsigned restart_calls;
void power_restart(void)
{
    assert(enabled && !in_handler && workload.finished && workload.next == 4 &&
           workload.completed == 3 && !workload.stopped && !g_panic_in_progress &&
           workload.restart_consumed && restart_tx_empty);
    ++restart_calls;
}

static void restart_frame(unsigned test)
{
    char line[128], token[33];
    memcpy(token, workload.terminal_request, sizeof(token));
    if (test == 2) token[0] = token[0] == '0' ? '1' : '0';
    int n = snprintf(line, sizeof(line), "@R1 %032x %016llx %s",
                     test == 4 ? 7u : 42u,
                     U64(workload.session + (test == 1)), token);
    assert(n == 86);
    snprintf(line + n, sizeof(line) - (size_t)n, " %08x\r\n",
             tasktest_transport_crc32(line, (unsigned)n));
    if (test == 3) line[87] = line[87] == '0' ? '1' : '0';
    if (test == 15) enqueue("xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx");
    if (test == 14) line[95] = 0;
    enqueue(line);
}

int main(int argc, char **argv)
{
    unsigned test = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 10) : 0;
    char *original[] = {argv[0], test == 17 ? "12" : "11", NULL};
    assert(workload_previous_main(2, original) == 0);
    if (test == 17) {
        assert(local_calls == 1 && !restart_calls && g_shell_active);
        puts("RESTART_WITH_LOCAL_KEYBOARD PASS");
        return 0;
    }
    unsigned before_reads = rbr_reads;
    if (test == 5) workload.finished = false;
    if (test == 6) workload.stopped = true;
    if (test == 7) workload.completed = 2;
    if (test == 8) ++workload.owner.id;
    if (test == 9) g_panic_in_progress = 1;
    if (test == 10) uart_error = 2;
    if (test == 11) restart_tx_empty = false;
    if (test == 12) g_serial_dead[workload_index] = 1;
    if (test == 16) enabled = false;
    restart_frame(test);
    for (unsigned i = 0; i < 10; ++i) serial_workload_control_poll_restart();
    if (test == 14) {
        assert(!restart_calls);
        enqueue("\r\n");
        serial_workload_control_poll_restart();
    }
    if (test == 13) {
        restart_frame(0);
        for (unsigned i = 0; i < 10; ++i) serial_workload_control_poll_restart();
    }
    if (test == 5 || test == 6 || test == 7 || test == 9 || test == 16)
        assert(rbr_reads == before_reads && !workload.restart_announced);
    bool expected = test == 0 || test == 13 || test == 14;
    assert(restart_calls == (expected ? 1u : 0u));
    if (test == 11) assert(sleeps >= 1000 && strstr(wire, "[R1] FAIL tx_drain"));
    printf("RESTART_CASE %u PASS resets=%u\n", test, restart_calls);
    return 0;
}
