/* The hosted seam provides task identity, clock, IRQ and UART I/O. */
#include SERIAL_HOST_SEAM

int main(int argc, char **argv)
{
    assert(argc == 2);
    (void)together;
    g_serial_inited = 1;
    g_serial_count = 1;
    g_serial_ports[0] = 0x2f8;
    uint64_t session = 99;
    assert(serial_measurement_begin("OP\n"));
    assert(!serial_measurement_begin("DUP\n"));
    if (!strcmp(argv[1], "exclusive")) {
        assert(!serial_test_defer_begin(&session) && session == 99);
        assert(serial_measurement_end("END"));
    } else {
        assert(!strcmp(argv[1], "nested"));
        ++current.id;
        assert(!serial_test_defer_begin(&session) && session == 99);
        assert(!serial_measurement_end("WRONG_TASK"));
        --current.id;
        ++current.lifecycle_generation;
        assert(!serial_test_defer_begin(&session) && session == 99);
        assert(!serial_measurement_end("STALE"));
        --current.lifecycle_generation;
        serial_write_all("before\n");
        assert(serial_test_defer_begin(&session) && session == 1);
        assert(!serial_measurement_end("EARLY") && capture.active);
        assert(!serial_test_defer_begin(&session) && session == 1);
        size_t mark = written;
        serial_write_all("a\nb\n");
        assert(written == mark);
        ++current.lifecycle_generation;
        assert(!serial_test_defer_end(session));
        --current.lifecycle_generation;
        assert(serial_test_defer_end(session));
        assert(!serial_test_defer_begin(&session) && session == 1);
        serial_write_all("after\n");
        assert(serial_measurement_end("END"));
        assert(!serial_measurement_end("LATE"));
        assert(serial_measurement_begin("OP\n"));
        assert(serial_test_defer_begin(&session) && session == 2);
        serial_write_all("second\n");
        assert(serial_test_defer_end(session));
        assert(serial_measurement_end("END"));
    }
    assert(host_irq && !capture.active && !diagnostic_tx.active);
    assert(fwrite(transcript, 1, written, stdout) == written);
    return 0;
}
