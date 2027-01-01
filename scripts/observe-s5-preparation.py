#!/usr/bin/env python3
"""Collect a reference S5 trace using saved tables and simulated regions only.

The external ACPICA utility never participates in the HobbyOS build. Its
observations cannot authorize an access or certify a hardware transition.
"""
import argparse
import collections
import hashlib
import json
import os
from pathlib import Path
import re
import resource
import shutil
import struct
import subprocess


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def inputs(directory):
    tables = sorted((p for p in directory.glob("SSDT*") if re.fullmatch(r"SSDT\d*", p.name)),
                    key=lambda p: (int(p.name[4:] or 0), p.name))
    for p in tables:
        if not p.is_file() or p.is_symlink():
            raise ValueError(f"invalid table {p.name}")
    return tables


def validate(path, signature):
    if path.is_symlink() or not path.is_file() or not 36 <= path.stat().st_size <= 16 << 20:
        raise ValueError(f"invalid size or file type for {path.name}")
    data = path.read_bytes()
    if struct.unpack_from("<4sI", data) != (signature, len(data)) or sum(data) % 256:
        raise ValueError(f"invalid signature, extent or checksum for {path.name}")
    return hashlib.sha256(data).hexdigest()


def summarize(text):
    result = {"loader_diagnostics": 0, "methods": [], "regions": collections.Counter()}
    prefix, start, body = text.partition("Evaluating \\_S5\n")
    if not start or "ACPI: No outstanding allocations" not in body:
        raise ValueError("incomplete reference session")
    result["loader_diagnostics"] = sum("Error" in line or "Warning" in line
                                       for line in prefix.splitlines())
    s5, rest = body.split("Evaluating \\_TTS\n")
    tts, rest = rest.split("Evaluating \\_PTS\n")
    pts, sst = rest.split("Evaluating \\_SI._SST\n")
    result["s5_integers"] = [int(x, 16) for x in re.findall(r"\[Integer\] = ([A-Fa-f0-9]+)", s5)]
    for name, section in (("_TTS", tts), ("_PTS", pts), ("_SI._SST", sst)):
        failure = re.search(r"failed with status (AE_[A-Z_]+)", section)
        if failure:
            result[name] = failure[1]
        elif "evaluation of \\" + name in section or "Evaluation of \\" + name + " returned" in section:
            result[name] = "returned"
        else:
            raise ValueError(f"missing evaluation result for {name}")
    stack = []
    for line in pts.splitlines():
        call = re.search(r"Method (Begin|End) \[[^:]+:([^]]+)\]", line)
        if call and call[1] == "Begin":
            result["methods"].append({"depth": len(stack), "name": call[2]})
            stack.append(call[2])
        elif call and (not stack or stack.pop() != call[2]):
            raise ValueError("unbalanced method trace")
        region = re.match(r"AcpiExec: (SystemMemory (?:Read|Write)|Region access on SpaceId \w+)", line)
        if region:
            result["regions"][region[1]] += 1
    if stack or (result["_PTS"] == "returned" and
                 result["methods"][:1] != [{"depth": 0, "name": "\\_PTS"}]):
        raise ValueError("incomplete _PTS trace")
    return result


def main():
    ap = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    ap.add_argument("--tables", required=True, type=Path)
    ap.add_argument("--output", required=True, type=Path)
    ap.add_argument("--acpiexec", default="acpiexec")
    args = ap.parse_args()
    os.umask(0o077)
    tool = shutil.which(args.acpiexec)
    if not tool:
        ap.error("acpiexec from acpica-tools is required")
    tool = Path(tool).resolve(strict=True)
    folder = args.tables.resolve(strict=True)
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    resource.setrlimit(resource.RLIMIT_FSIZE, (16 << 20, 16 << 20))
    resource.setrlimit(resource.RLIMIT_AS, (512 << 20, 512 << 20))
    tables = [folder / "DSDT", *inputs(folder)]
    extra = inputs(folder / "dynamic")
    report = {"scope": "simulated-regions-only", "hardware": False, "kernel": False,
              "tool_sha256": digest(tool), "profiles": {}}
    commands = (r"evaluate \_S5; evaluate \_TTS 5; trace method; "
                r"evaluate \_PTS 5; trace disable; evaluate \_SI._SST 0")
    for profile, active in (("firmware", tables), ("with-dynamic", tables + extra)):
        if profile == "with-dynamic" and not extra:
            continue
        hashes = {str(p.relative_to(folder)): validate(p, b"SSDT" if i else b"DSDT")
                  for i, p in enumerate(active)}
        log = out / (profile + ".log")
        # Keep the default region simulator enabled. Do not run initialization
        # methods or assume that simulated values match the running machine.
        with log.open("xb") as stream:
            subprocess.run([tool, "-di", "-vr", "-to", "1", "-b", commands, *active],
                           stdin=subprocess.DEVNULL, stdout=stream, stderr=subprocess.STDOUT,
                           check=True, cwd=out, timeout=45, env={"LC_ALL": "C", "PATH": "/usr/bin:/bin"})
        if any(digest(folder / p) != value for p, value in hashes.items()):
            raise ValueError("input changed")
        row = summarize(log.read_text(errors="replace"))
        report["profiles"][profile] = dict(row, inputs=hashes, capture=digest(log))
        print(profile, json.dumps(row, sort_keys=True))
    if digest(tool) != report["tool_sha256"]:
        raise ValueError("reference utility changed")
    (out / "observations.json").write_text(json.dumps(report, indent=2, sort_keys=True) + "\n")


if __name__ == "__main__":
    main()
