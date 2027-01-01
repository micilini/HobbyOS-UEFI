#!/usr/bin/env python3
"""Capture only a task-owned trace instance around an unprivileged native runner.

The collector changes no guest launcher, affinity, scheduler policy or global
trace setting. An explicit runner placement experiment is recorded separately.
The parent seeds event-fork before releasing the child to exec. Text
events retain their kernel formats and raw x86-tsc timestamps. Analysis is a
separate unprivileged operation.
"""
import argparse
import datetime
import gzip
import hashlib
import json
import os
from pathlib import Path
import pwd
import select
import signal
import socket
import sys
import time
import uuid

TRACE = Path("/sys/kernel/tracing")
EVENTS = ("kvm/kvm_write_tsc_offset",
          "kvm/kvm_track_tsc", "kvm/kvm_pvclock_update",
          "sched/sched_switch", "sched/sched_wakeup", "sched/sched_waking",
          "sched/sched_process_fork", "sched/sched_process_exit", "sched/sched_process_free",
          "syscalls/sys_enter_ioctl")
WINDOW_EVENTS = ("kvm/kvm_entry", "kvm/kvm_exit")
IOCTL_FILTER = "cmd == 44545 || cmd == 44609 || cmd == 44706 || cmd == 44707"
SETTINGS = ("current_tracer", "tracing_on", "trace_clock", "buffer_size_kb", "trace_options",
            "set_event", "set_event_pid", "set_event_notrace_pid")


def write_json(path, value):
    with path.open("x") as stream:
        json.dump(value, stream, indent=2)
        stream.write("\n")


def global_state():
    return {name: (TRACE / name).read_text() for name in SETTINGS}


def configuration(instance):
    return {name: (instance / name).read_text() for name in SETTINGS}


def stats(instance):
    return {p.parent.name: p.read_text() for p in sorted((instance / "per_cpu").glob("cpu*/stats"))}


class KvmWindows:
    """A second owned instance gates both KVM events with one tracing_on write.

    The continuous instance retains scheduler, lifetime and TSC configuration.
    Native before-command files arm collection; PAIRING is emitted only after
    the calibration workers have joined. Neither marker aligns guest clocks.
    An open window at shutdown remains an explicitly incomplete window.
    """
    def __init__(self, output, binary_reader=None):
        self.output = output
        self.binary_reader = binary_reader
        self.binary_streams = []
        self.instance = TRACE / "instances" / (("observer-binary-windows-" if binary_reader else "observer-windows-") + uuid.uuid4().hex)
        self.instance.mkdir()
        self.set("tracing_on", 0)
        self.set("trace_clock", "x86-tsc")
        self.set("buffer_size_kb", 16384 if binary_reader else 4096)
        self.set("options/event-fork", 1)
        for event in WINDOW_EVENTS:
            target = output / "formats" / event
            target.mkdir(parents=True)
            (target / "format").write_bytes((self.instance / "events" / event / "format").read_bytes())
            self.set("events/" + event + "/enable", 1)
        self.fd = None if binary_reader else os.open(self.instance / "trace_pipe", os.O_RDONLY | os.O_NONBLOCK)
        self.stream = None
        self.role = 0
        self.raw_bytes = 0
        self.records = []

    def set(self, name, value):
        (self.instance / name).write_text(str(value) + "\n")

    def seed(self, pid):
        self.set("set_event_pid", pid)
        write_json(self.output / "window-configuration.json", configuration(self.instance))

    def pump(self):
        count = 0
        if self.stream is None:
            return count
        if self.binary_reader:
            self.stream.check()
            return 0
        while True:
            try:
                chunk = os.read(self.fd, 65536)
            except BlockingIOError:
                break
            if not chunk:
                break
            self.stream.write(chunk)
            self.raw_bytes += len(chunk)
            count += len(chunk)
            if count >= 1048576:
                break
        return count

    def update(self, evidence, serial):
        if self.role > 1:
            return
        before = evidence / f"host-command-{2 if self.role == 0 else 4}-before.json"
        if self.stream is None and before.exists():
            self.record = {"role": self.role, "start_monotonic_ns": time.monotonic_ns(),
                "trigger": before.name, "trigger_sha256": hashlib.sha256(before.read_bytes()).hexdigest(),
                "stats_before": stats(self.instance), "raw_start": self.raw_bytes}
            if self.binary_reader:
                from irq_host_binary_capture import RawCapture
                self.stream = RawCapture(self.instance, self.output / f"kvm-window-{self.role}",
                    self.binary_reader, 512 * 1024 * 1024, Path(__file__).resolve().parents[1].stat().st_uid)
                self.binary_streams.append(self.stream)
            else:
                self.stream = gzip.open(self.output / f"kvm-window-{self.role}.txt.gz", "xb", compresslevel=1)
            self.set("tracing_on", 1)
        marker = f"[IRQ_LATENCY][PAIRING] role={self.role} ".encode()
        if self.stream is not None and marker in serial:
            self.finish("JOINED_CALIBRATION_REPORT")

    def finish(self, cause):
        if self.stream is None:
            return
        self.set("tracing_on", 0)
        if not self.binary_reader:
            while self.pump():
                pass
        try:
            self.stream.close()
        except ValueError as error:
            cause = str(error)
        if self.binary_reader:
            self.raw_bytes += self.stream.raw_bytes
        self.stream = None
        self.record.update(stop_monotonic_ns=time.monotonic_ns(), stop_cause=cause,
            stats_after=stats(self.instance), raw_bytes=self.raw_bytes-self.record["raw_start"])
        self.records.append(self.record)
        self.role += 1

    def close(self):
        self.finish("NATIVE_EXIT_BEFORE_JOIN_MARKER")
        self.set("tracing_on", 0)
        if self.fd is not None:
            os.close(self.fd)
        for event in WINDOW_EVENTS:
            self.set("events/" + event + "/enable", 0)
        self.instance.rmdir()
        write_json(self.output / "windows.json", {"records": self.records,
            "instance": str(self.instance), "instance_removed": not self.instance.exists(),
            "raw_bytes": self.raw_bytes, "serial_is_clock_anchor": False})


def qmp_identity(launch):
    argv = launch["argv"]
    address = argv[argv.index("-qmp") + 1]
    if not address.startswith("unix:"):
        raise ValueError("Owned QMP local socket required")
    transcript = []
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as client:
        client.settimeout(2)
        client.connect(address[5:].split(",")[0])
        with client.makefile("rwb", buffering=0) as stream:
            def receive():
                row = json.loads(stream.readline(1048576))
                transcript.append({"receive": row})
                return row
            if "QMP" not in receive():
                raise ValueError("QMP greeting missing")
            def request(command, arguments=None):
                row = {"execute": command, "id": "observer-host-" + str(len(transcript))}
                if arguments is not None:
                    row["arguments"] = arguments
                transcript.append({"send": row})
                stream.write((json.dumps(row) + "\n").encode())
                for _ in range(64):
                    reply = receive()
                    if reply.get("id") == row["id"]:
                        if "error" in reply or "return" not in reply:
                            raise ValueError("QMP identity rejected: " + repr(reply))
                        return reply["return"]
                raise ValueError("QMP event bound")
            request("qmp_capabilities")
            vm = request("query-uuid")["UUID"]
            cpus = request("query-cpus-fast")
            for cpu in cpus:
                cpu["apic-id"] = request("qom-get", {"path": cpu["qom-path"], "property": "apic-id"})
                cpu["proc-stat"] = Path("/proc").joinpath(str(cpu["thread-id"]), "stat").read_text()
                cpu["proc-identity"] = {line.split(":",1)[0]: line.split(":",1)[1].strip()
                    for line in Path("/proc").joinpath(str(cpu["thread-id"]), "status").read_text().splitlines()
                    if line.split(":",1)[0] in ("Tgid", "Pid", "PPid", "NSpid")}
    if vm != launch["vm_id"]:
        raise ValueError("QMP VM UUID mismatch")
    return {"vm_id": vm, "cpus": cpus, "transcript": transcript,
            "observed_monotonic_ns": time.monotonic_ns()}


def capture(output, specification, trace, binary_reader=None):
    if os.getuid() != 0:
        raise ValueError("Private trace configuration requires the already-authorized root context")
    root = Path(__file__).resolve().parent.parent
    output = output.resolve()
    output.relative_to(root / "backups")
    output.mkdir(parents=True, exist_ok=False)
    argv = specification["argv"]
    if not argv or not all(isinstance(a, str) and a for a in argv):
        raise ValueError("Invalid runner argv")
    owner = root.stat().st_uid
    if owner == 0:
        raise ValueError("An unprivileged checkout owner is required")
    user = pwd.getpwuid(owner)
    before = global_state()
    initial_instances = sorted(p.name for p in (TRACE / "instances").iterdir())
    write_json(output / "global-before.json", before)
    started = datetime.datetime.now(datetime.timezone.utc).isoformat()
    instance = None
    child = None
    trace_fd = None
    released = False
    child_status = None
    raw_bytes = 0
    stop_cause = None
    identity_errors = []
    identity = None
    windows = None
    binary_stream = None
    serial_path = None
    serial = b""
    try:
        if trace:
            instance = TRACE / "instances" / (("observer-binary-control-" if binary_reader else "observer-") + uuid.uuid4().hex)
            instance.mkdir()
            def setting(name, value):
                (instance / name).write_text(str(value) + "\n")
            setting("tracing_on", 0)
            setting("trace_clock", "x86-tsc")
            setting("buffer_size_kb", 16384 if binary_reader else 4096)
            setting("options/event-fork", 1)
            setting("events/syscalls/sys_enter_ioctl/filter", IOCTL_FILTER)
            write_json(output / "event-filters.json", {"syscalls/sys_enter_ioctl":
                (instance / "events/syscalls/sys_enter_ioctl/filter").read_text()})
            for event in EVENTS:
                target = output / "formats" / event
                target.mkdir(parents=True)
                (target / "format").write_bytes((instance / "events" / event / "format").read_bytes())
                setting("events/" + event + "/enable", 1)
            windows = KvmWindows(output, binary_reader)
            if binary_reader:
                (output / "header_page").write_bytes((TRACE / "events/header_page").read_bytes())
                (output / "header_event").write_bytes((TRACE / "events/header_event").read_bytes())
        gate_read, gate_write = os.pipe()
        child = os.fork()
        if child == 0:
            try:
                os.close(gate_write)
                if os.read(gate_read, 1) != b"1":
                    os._exit(125)
                os.close(gate_read)
                os.initgroups(user.pw_name, user.pw_gid)
                os.setgid(user.pw_gid)
                os.setuid(owner)
                os.chdir(root)
                for number, name in ((1, "runner.stdout"), (2, "runner.stderr")):
                    fd = os.open(output / name, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o644)
                    os.dup2(fd, number)
                    os.close(fd)
                environment = dict(os.environ, PYTHONDONTWRITEBYTECODE="1")
                os.execvpe(argv[0], argv, environment)
            except BaseException:
                os._exit(126)
        os.close(gate_read)
        os.chown(output, owner, user.pw_gid)
        write_json(output / "start.json", {"started_utc": started, "seed_pid": child,
            "seed_stat": Path(f"/proc/{child}/stat").read_text(), "argv": argv,
            "instance": str(instance) if instance else None, "runner_uid": owner,
            "maximum_raw_bytes": (1280 if binary_reader else 256) * 1024 * 1024, "maximum_seconds": 3600,
            "pre_exec_gate": True,
            "host_affinity_changed": None if specification.get("owned_qemu_placement") else False,
            **({"owned_qemu_placement": specification["owned_qemu_placement"],
                "placement_scope": "Runner application receipt records actual owned-QEMU changes; collector changes none"}
               if specification.get("owned_qemu_placement") else {})})
        if trace:
            setting("set_event_pid", child)
            windows.seed(child)
            write_json(output / "configuration.json", configuration(instance))
            write_json(output / "stats-before.json", stats(instance))
            if binary_reader:
                from irq_host_binary_capture import RawCapture
                binary_stream = RawCapture(instance, output / "continuous", binary_reader, 256 * 1024 * 1024, owner)
            else:
                trace_fd = os.open(instance / "trace_pipe", os.O_RDONLY | os.O_NONBLOCK)
            setting("tracing_on", 1)
        os.write(gate_write, b"1")
        os.close(gate_write)
        released = True
        begin = time.monotonic()
        last_identity = 0
        with gzip.open(output / "host-trace.txt.gz", "xb", compresslevel=1) as stream:
            while True:
                if binary_stream is not None:
                    binary_stream.check()
                    raw_bytes = binary_stream.raw_bytes
                    windows.pump()
                    time.sleep(0.005)
                elif trace_fd is not None:
                    ready, _, _ = select.select([trace_fd], [], [], 0.02)
                    if ready:
                        try:
                            chunk = os.read(trace_fd, 65536)
                        except BlockingIOError:
                            chunk = b""
                        if chunk:
                            raw_bytes += len(chunk)
                            stream.write(chunk)
                    windows.pump()
                    if raw_bytes + windows.raw_bytes > 256 * 1024 * 1024 and stop_cause is None:
                        setting("tracing_on", 0)
                        windows.finish("RAW_BYTE_LIMIT")
                        stop_cause = "RAW_BYTE_LIMIT"
                else:
                    time.sleep(0.02)
                now = time.monotonic()
                evidence = Path(specification.get("evidence", "/nonexistent"))
                if windows and stop_cause is None:
                    if serial_path is None and (evidence / "launch.json").exists():
                        launch_argv = json.loads((evidence / "launch.json").read_text())["argv"]
                        address = launch_argv[launch_argv.index("-serial")+1]
                        if not address.startswith("file:"):
                            raise ValueError("Window capture requires the declared native file serial backend")
                        serial_path = Path(address[5:])
                    if serial_path is not None and serial_path.exists():
                        with serial_path.open("rb") as source:
                            source.seek(len(serial))
                            serial += source.read()
                    previous_role, was_active = windows.role, windows.stream is not None
                    continuous_before = binary_stream.positions() if binary_stream else raw_bytes
                    windows.update(evidence, serial)
                    if not was_active and windows.stream is not None:
                        windows.record["continuous_raw_begin"] = continuous_before
                    if windows.role != previous_role and binary_stream:
                        windows.records[-1]["continuous_raw_end"] = binary_stream.positions()
                    if windows.role != previous_role and not binary_stream:
                        # Drain every already committed scheduler/configuration
                        # record after stopping the KVM window. Extra records
                        # widen the residency check; they cannot hide migration.
                        while True:
                            try:
                                chunk = os.read(trace_fd, 65536)
                            except BlockingIOError:
                                break
                            if not chunk:
                                break
                            stream.write(chunk)
                            raw_bytes += len(chunk)
                        windows.records[-1]["continuous_raw_end"] = raw_bytes
                if identity is None and now - last_identity > 0.2 and (evidence / "launch.json").exists():
                    last_identity = now
                    try:
                        identity = qmp_identity(json.loads((evidence / "launch.json").read_text()))
                        write_json(output / "qmp-identity.json", identity)
                    except (OSError, ValueError, KeyError) as error:
                        identity_errors.append({"monotonic_ns": time.monotonic_ns(), "error": repr(error)})
                        if len(identity_errors) >= 10:
                            stop_cause = stop_cause or "IDENTITY_UNAVAILABLE"
                            if trace:
                                setting("tracing_on", 0)
                                windows.finish("IDENTITY_UNAVAILABLE")
                pid, status = os.waitpid(child, os.WNOHANG)
                if pid:
                    child_status = os.waitstatus_to_exitcode(status)
                    break
                if now - begin > 3600:
                    stop_cause = "TIME_BOUND"
                    if trace:
                        setting("tracing_on", 0)
                    # The native runner owns VM shutdown; interrupt only this
                    # task's runner, which handles KeyboardInterrupt in finally.
                    os.kill(child, signal.SIGINT)
            if trace:
                setting("tracing_on", 0)
                if binary_stream:
                    binary_stream.close()
                    raw_bytes = binary_stream.raw_bytes
                while trace_fd is not None:
                    try:
                        chunk = os.read(trace_fd, 65536)
                    except BlockingIOError:
                        break
                    if not chunk:
                        break
                    stream.write(chunk)
                    raw_bytes += len(chunk)
                write_json(output / "stats-after.json", stats(instance))
    except BaseException as error:
        stop_cause = stop_cause or type(error).__name__ + ":" + str(error)
        if child and released and child_status is None:
            try:
                os.kill(child, signal.SIGINT)
                _, status = os.waitpid(child, 0)
                child_status = os.waitstatus_to_exitcode(status)
            except ProcessLookupError:
                pass
        raise
    finally:
        if trace_fd is not None:
            os.close(trace_fd)
        if child and not released:
            os.close(gate_write)
            os.waitpid(child, 0)
        if instance is not None:
            (instance / "tracing_on").write_text("0\n")
            if binary_stream and not binary_stream.closed:
                try:
                    binary_stream.close()
                except ValueError as error:
                    stop_cause = stop_cause or str(error)
            if not (output / "stats-after.json").exists():
                write_json(output / "stats-after.json", stats(instance))
            for event in EVENTS:
                (instance / "events" / event / "enable").write_text("0\n")
            instance.rmdir()
        if windows is not None:
            windows.close()
        if binary_stream:
            binary_stream.archive()
            for item in windows.binary_streams:
                item.archive()
        after = global_state()
        write_json(output / "global-after.json", after)
        remaining = sorted(p.name for p in (TRACE / "instances").iterdir())
        write_json(output / "capture.json", {"finished_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
            "child_exit_status": child_status, "trace_enabled": trace, "raw_bytes": raw_bytes,
            "binary_capture": bool(binary_reader), "windowed_capture": bool(windows), "window_raw_bytes": windows.raw_bytes if windows else 0,
            "stop_cause": stop_cause, "identity_errors": identity_errors,
            "global_configuration_unchanged": before == after,
            "instance_removed": instance is None or not instance.exists(),
            "instances_before": initial_instances, "instances_after": remaining,
            "qualification_oracle_changed": False, "timing_acceptance": False})
        if before != after or initial_instances != remaining:
            raise ValueError("Tracing isolation state differs; no restoration of foreign state attempted")
    return child_status


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--command-json", type=Path, required=True)
    parser.add_argument("--trace", action="store_true")
    parser.add_argument("--binary-reader", type=Path)
    args = parser.parse_args()
    status = capture(args.output, json.loads(args.command_json.read_text()), args.trace, args.binary_reader)
    print(json.dumps({"collector_completed": True, "child_exit_status": status,
                      "output": str(args.output), "timing_acceptance": False}))
