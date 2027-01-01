#include "cmd_usbdiag.h"
#include "../../drivers/usb/xhci/xhci.h"
#include "../../drivers/serial.h"
#include "../../libc/string.h"

int cmd_usbdiag(int argc, char **argv)
{
#ifdef HOBBYOS_SELFTEST
    if (argc == 2) {
        bool ok;
        if (!strcmp(argv[1], "cycle"))
            ok = xhci_test_recovery(false);
        else if (!strcmp(argv[1], "refuse"))
            ok = xhci_test_recovery(true);
        else if (!strcmp(argv[1], "faults"))
            ok = xhci_test_faults();
        else if (!strcmp(argv[1], "quarantine"))
            ok = xhci_test_quarantine();
        else if (!strcmp(argv[1], "isolate"))
            ok = xhci_test_isolate();
        else if (!strcmp(argv[1], "recover"))
            ok = xhci_recover();
        else if (!strcmp(argv[1], "remove"))
            ok = xhci_test_removal();
        else
            return 1;
        serial_write_all(ok ? "[USB_TEST] complete\n" : "[USB_TEST] failed\n");
        return ok ? 0 : 1;
    }
#else
    (void)argc;
    (void)argv;
#endif
    xhci_report_state(XHCI_REPORT_DEVICES);
    if (xhci_interrupt_state_ready())
        xhci_diag_latency();
    return 0;
}
