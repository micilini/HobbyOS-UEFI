#!/usr/bin/env python3
"""Compile the xHCI completion and requeue path through the real HID driver and FIFO."""
import argparse
from pathlib import Path
import runpy

SOURCE = Path("kernel/src/drivers/usb/xhci/xhci.c")
CASES = ("ownership", "refusals", "incomplete", "reuse", "generation", "wrap", "disconnected")
MUTATIONS = {
    "event-data": ("refusals", "max_slots || event_data ||", "max_slots || (event_data && !param) ||",
                   "base, true, 1, 0"),
    "wrong-dci": ("refusals", "dci <= 1 || dci != xhci_driver[hc].slot_kbd_dci[slot] ||",
                  "dci <= 1 ||", "1, 2, 2, base"),
    "unaligned": ("refusals", "param < base || (param & 15u) ||", "param < base ||", "base + 1"),
    "link-trb": ("refusals", "param - base >= 255u *", "param - base > 255u *", "address(1, 255)"),
    "retiring": ("refusals", "xhci_driver[hc].slot_retiring[slot] != XHCI_SLOT_ACTIVE || "
                 "slot_pages[hc][slot].disconnected ||", "slot_pages[hc][slot].disconnected ||",
                 "1, 2, 3, base, false"),
    "disconnected": ("disconnected", "slot_pages[hc][slot].disconnected ||", "",
                     "!bells[3][63].Target"),
    "no-lifecycle": ("refusals", "!xhci_driver[hc].slot_lifecycle[slot] || !xhci_driver[hc].slot_kbd_rings[slot]",
                     "!xhci_driver[hc].slot_kbd_rings[slot]", "1, 2, 3, base, false"),
    "keep-trb": ("ownership", "xhci_driver[hc].slot_kbd_trb_buf[slot][index] = NULL;",
                 "xhci_driver[hc].slot_kbd_trb_buf[slot][index] = buf;",
                 "!d->slot_kbd_trb_buf[slot][index]"),
    "short-transfer": ("incomplete", "(cc == 1 || cc == 13) && residual == 0",
                       "(cc == 1 || cc == 13) && residual <= 1", "!complete(1, 2, index++"),
    "failed-transfer": ("incomplete", "(cc == 1 || cc == 13) && residual == 0",
                        "(cc == 1 || cc == 13 || cc == 6) && residual == 0", "!complete(1, 2, index++"),
    "retained-buffer": ("reuse", "complete ? report : NULL, now", "complete ? buf : NULL, now",
                        "e.value == value"),
    "wrong-source": ("ownership", "keyboard_usb_report(hc, slot, binding, complete",
                     "keyboard_usb_report(0, slot, binding, complete", "e.controller == hc"),
    "late-binding": ("generation", "keyboard_usb_report(hc, slot, binding, complete",
                     "keyboard_usb_report(hc, slot, keyboard_binding[hc][slot], complete",
                     "INPUT_QUEUE_POP_EMPTY"),
    "stale-feedback": ("generation", "if (binding == keyboard_binding[hc][slot]) {",
                       "if (binding) {", "!complete(2, 63"),
}

if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    runner = runpy.run_path(str(Path(__file__).with_name("test-keyboard-hid.py")))
    runner["campaign"](parser.parse_args().output, Path("scripts/xhci-hid-host.c"), SOURCE,
                       "XHCI_SOURCE", CASES, MUTATIONS,
                       (Path("scripts/test-xhci-hid.py"), SOURCE.with_suffix(".h"),
                        SOURCE.with_name("xhci_dma.h"), SOURCE.with_name("xhci_slot_pages.h")))
