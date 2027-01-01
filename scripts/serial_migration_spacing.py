"""Optional host-side gate for the x86-64 migration profile with stack diagnostics.

Call controller.check() even while waiting. Just before each transmit(), use
can_transmit(controller, cpus, time.monotonic_ns()). Run audit() on the sealed
DONE prefix after the ordinary H2 replay. Neither operation sends a byte,
extends the command deadline, nor retries a refused request.
"""

import re
import zlib

from serial_session import require


# The kernel can drain queued logs after the H2 end record, while the shell
# is still reserved. Cover its two-second TX budget plus a transport margin.
QUIET = 2_100_000_000
MIGRATION = "taskmantest migration "


def _row(raw, pattern):
    matches = list(re.finditer(pattern + rb"\r\n", raw, re.M))
    require(len(matches) <= 1, "DUPLICATE_RETIREMENT_RECORD")
    return matches[0] if matches else None


def _crc(row):
    body, separator, value = row[0][:-2].rpartition(b" crc=")
    require(separator and value == f"{zlib.crc32(body):08x}".encode(), "RETIREMENT_CRC")
    return value.decode()


def ready(raw, cpus):
    """Return the matched USB activation stack retirement, or None while incomplete."""
    require(cpus in (4, 24), "MIGRATION_POPULATION")
    owner = _row(raw, rb"^\[BOOT\]\[USB_SERVICE_OWNER\] id=([1-9]\d*) generation=([1-9]\d*)")
    if not owner:
        return None
    task, life = owner.groups()
    free = _row(raw, rb"^\[REAPER\] FREE id=" + task +
                rb" generation=[1-9]\d* reason=NORMAL stack_bytes=16384")
    if not free:
        return None
    require(owner.end() <= free.start(), "USB_WORKER_ORDER")

    # The zombie sequence in FREE is independent of the stack generation.
    # Bind the task by its lifetime, then join the two stack records by
    # slot, stack generation and shootdown request.
    identity = b" task=" + task + b" lifecycle=" + life + b" "
    stack = _row(raw, rb"^\[STACK_GUARD\]\[RETIRE\] [^\r\n]*" + identity + rb"[^\r\n]*")
    if not stack:
        return None
    require(free.end() <= stack.start(), "STACK_ORDER")
    stack_crc = _crc(stack)
    mask = f"{(1 << cpus) - 1:x}".encode()
    fields = re.fullmatch(
        rb"\[STACK_GUARD\]\[RETIRE\] slot=([1-9]\d*) generation=([1-9]\d*)" + identity +
        rb"base=[a-f0-9]{16} physical=[a-f0-9]{16} bytes=16384 request=([1-9]\d*) requested=" +
        mask + b" acknowledged=" + mask + rb" status=COMPLETE crc=[a-f0-9]{8}\r\n", stack[0])
    require(fields, "STACK_RETIREMENT")
    slot, generation, request = map(int, fields.groups())
    prefix = (f"[STACK_REQUEST][RETIRE] slot={slot} generation={generation} "
              f"request={request} ").encode()
    completion = _row(raw, b"^" + re.escape(prefix) + rb"[^\r\n]*")
    if not completion:
        return None
    require(stack.end() <= completion.start(), "REQUEST_ORDER")
    request_crc = _crc(completion)
    counts = (f"cpus={cpus} targets={cpus} ack={cpus} missing=0 failed=0 "
              f"send_failed=0 notifications={cpus - 1} ").encode()
    elapsed = re.fullmatch(
        counts + rb"spins=\d+ elapsed_ns=(\d+) limit_ns=1000000000 status=0 crc=[a-f0-9]{8}\r\n",
        completion[0][len(prefix):])
    require(elapsed and int(elapsed[1]) < 1_000_000_000, "RETIREMENT_ACK")
    return dict(task=int(task), life=int(life), slot=slot, generation=generation,
                request=request, mask=mask.decode(), crc=stack_crc, retired_end=stack.end(),
                request_end=completion.end(), request_crc=request_crc)


def can_transmit(state, cpus, now_ns):
    """Gate only the first byte of the migration command and final statistics."""
    cmd = state.command or ""
    if state.sent or not (cmd.startswith(MIGRATION) or cmd == "@2#"):
        return True
    require(state.stage == "WAIT" and len(state.requests) == (4 if cmd == "@2#" else 3)
            and state.requests[1]["command"] == "cpu"
            and state.requests[2]["command"].startswith(MIGRATION), "MIGRATION_SEQUENCE")
    if state.partial or not state.trace or state.trace[-1][0] != "rx":
        return False
    if now_ns - state.trace[-1][1] < QUIET:
        return False
    return ready(state.raw, cpus) is not None


def audit(raw, receipt, cpus):
    """Independently check the first actual TX time, not the earlier enqueue time."""
    requests = receipt["requests"]
    require(len(requests) == 4 and requests[2]["command"].startswith(MIGRATION)
            and [r["command"] for r in requests] == ["@2?", "cpu", requests[2]["command"], "@2#"],
            "MIGRATION_PLAN")
    retirement = ready(raw, cpus)
    require(retirement, "MISSING_RETIREMENT")
    observed = []
    size = 0
    last_rx = None
    for event, when, *args in receipt["trace"]:
        if event == "rx":
            size += args[0]
            last_rx = when
            continue
        index = len(observed) + 2
        if index == 4:
            break
        request = requests[index]
        if event == "tx" and when == request["start_ns"]:
            require(last_rx is not None and when - last_rx >= QUIET, "MIGRATION_TX_OVERLAP")
            require(request["rx_offset"] <= size <= len(raw), "MIGRATION_TX_OFFSET")
            prefix = raw[:size]
            require(prefix.endswith(b"\r\n") and ready(prefix, cpus) == retirement
                    and prefix.count(b"@H2 E ") == index - 1, "MIGRATION_TX_BEFORE_COMPLETION")
            observed.append(dict(command=request["command"], rx_before_first_byte=size,
                                 start_ns=when, last_rx_ns=last_rx, quiet_ns=when-last_rx))
        last_rx = None
    require(len(observed) == 2, "MISSING_MIGRATION_TX")
    return dict(retirement=retirement, quiet_min_ns=QUIET, observed=observed)
