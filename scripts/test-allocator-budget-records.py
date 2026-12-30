#!/usr/bin/env python3
"""Exercise the split-budget reader against a complete native allocator capture."""
import argparse
import copy
import hashlib
import importlib.util
import json
from pathlib import Path
import re
import zlib

import allocator_budget_evidence as budget
from numa_verify import require
from serial_defer_evidence import validate_scope

spec = importlib.util.spec_from_file_location('allocator_guests', Path(__file__).with_name('per-cpu-allocator-guests.py'))
cache = importlib.util.module_from_spec(spec)
spec.loader.exec_module(cache)


def sha(raw):
    return hashlib.sha256(raw).hexdigest()


def encode(rows):
    result = []
    for row in rows:
        body = row['tag'] + ' ' + ' '.join(f'{k}={v}' for k, v in row.items() if k != 'tag')
        result.append(body + f' crc={zlib.crc32(body.encode()):08x}\n')
    return ''.join(result).encode()


def controls(directory):
    raw = (directory/'qemu-serial.log').read_bytes()
    commands = [json.loads(line) for line in (directory/'commands.jsonl').read_text().splitlines()]
    selected = [r for r in commands if r['payload'] == 'alloctest cache']
    require(len(selected) == 1 and selected[0]['handler_status'] == 0 and
            selected[0]['observer_status'] == 'COMPLETED' and selected[0]['deadline_seconds'] == 180,
            'ALLOCATOR_CONTROL_HANDLER')
    command = selected[0]
    from numa_integration_verify import allocator_profile
    meta=json.loads((directory/'launch.json').read_text())
    require(allocator_profile(meta)==budget.PROFILE,'ALLOCATOR_CONTROL_PROFILE')
    segment = raw[command['start_byte_count']:command['end_byte_count']]
    exported = validate_scope(segment, session=1)
    topology = {int(slot): (int(apic), role.decode()) for slot, apic, role in re.findall(
        rb'\[SMP\]\[CPU\] ONLINE slot=(\d+) apic=(\d+) role=(BSP|AP)', raw)}
    n = len(topology)
    rows = cache.decode(segment.decode().splitlines())
    def check(data, profile=budget.PROFILE):
        parsed = cache.decode(data.decode().splitlines())
        cache.validate(parsed, n, topology, capacity=n, budget_profile=profile)
        return budget.validate(parsed, n)
    positive = check(encode(rows))
    refused = {}
    for name, changed in (
        ('missing-profile',{k:v for k,v in meta.items() if k!='allocator_budget_profile'}),
        ('profile-source',dict(meta,source_files={**meta['source_files'],
            'kernel/src/shell/commands/allocator_test.h':'0'*64})),
        ('legacy-source',dict(meta,source_files={**meta['source_files'],
            'kernel/src/shell/commands/allocator_test.h':'223025131bfaa5a118ca3c16aeafabc7c6b678e03da04c37da3a00c7175dbbc3'}))):
        try: allocator_profile(changed)
        except ValueError as exc:
            require(str(exc)=='INTEGRATION_ALLOCATOR_PROFILE_SOURCE','ALLOCATOR_CONTROL_PROFILE_CAUSE')
            refused[name]=dict(cause=str(exc),sha256=sha(json.dumps(changed,sort_keys=True).encode()))
        else: raise ValueError('ALLOCATOR_CONTROL_ESCAPED '+name)
    def attempt(name, data, cause, profile=budget.PROFILE):
        try:
            check(data, profile)
        except ValueError as exc:
            require(str(exc) == cause, 'ALLOCATOR_CONTROL_CAUSE ' + name + ': ' + str(exc))
            refused[name] = dict(cause=cause, sha256=sha(data))
        else:
            raise ValueError('ALLOCATOR_CONTROL_ESCAPED ' + name)
    mutations = [
        ('schema', -1, 'schema', 2, 'ALLOCATOR_BUDGET_SCHEMA'),
        ('budget-failed', -1, 'status', 0, 'ALLOCATOR_BUDGET_SCHEMA'),
        ('preparation-allowance', -1, 'prepare_limit', 31_000_000_000, 'ALLOCATOR_BUDGET_LIMITS'),
        ('barrier-allowance', -1, 'barrier_limit', 11_000_000_000, 'ALLOCATOR_BUDGET_LIMITS'),
        ('reap-allowance', -1, 'reap_limit', 31_000_000_000, 'ALLOCATOR_BUDGET_LIMITS'),
        ('prepare-clockback', -1, 'prepare_end', rows[0]['run'] - 1, 'ALLOCATOR_PREPARATION_BOUND'),
        ('prepare-expired', -1, 'prepare_end', rows[0]['run'] + budget.PREPARATION_NS, 'ALLOCATOR_PREPARATION_BOUND'),
        ('prepare-origin', -1, 'prepare_begin', rows[0]['run'] + 1, 'ALLOCATOR_PREPARATION_BOUND'),
        ('barrier-origin', -1, 'barrier_begin', rows[-1]['barrier_begin'] + 1, 'ALLOCATOR_PREPARATION_BOUND'),
        ('barrier-clockback', 0, 'barrier_ns', rows[-1]['barrier_begin'] - 1, 'ALLOCATOR_BARRIER_BOUND'),
        ('barrier-expired', n-1, 'barrier_ns', rows[-1]['barrier_begin'] + budget.BARRIER_NS, 'ALLOCATOR_BARRIER_BOUND'),
        ('barrier-summary', -1, 'barriers_end', rows[-1]['barriers_end'] + 1, 'ALLOCATOR_REAP_BOUND'),
        ('reap-before-work', -1, 'reap_begin', rows[-1]['barriers_end'] - 1, 'ALLOCATOR_REAP_BOUND'),
        ('reap-expired', -1, 'reap_end', rows[-1]['reap_begin'] + budget.REAP_NS, 'ALLOCATOR_REAP_BOUND'),
        ('reap-clockback', -1, 'reap_end', rows[-1]['reap_begin'] - 1, 'ALLOCATOR_REAP_BOUND'),
        ('workload-rounds', 0, 'rounds', 1023, 'ALLOCATOR_WORKER'),
        ('workload-failure', -2, 'status', 0, 'ALLOCATOR_COMPLETION'),
        ('missing-ready', -2, 'ready', n-1, 'ALLOCATOR_COMPLETION'),
    ]
    for name, index, field, value, cause in mutations:
        altered = copy.deepcopy(rows)
        altered[index][field] = value
        attempt(name, encode(altered), cause)
    altered = copy.deepcopy(rows)
    del altered[0]['barrier_ns']
    attempt('missing-worker-time', encode(altered), 'ALLOCATOR_BARRIER_BOUND')
    attempt('missing-budget', encode(rows[:-1]), 'ALLOCATOR_BUDGET_POPULATION')
    attempt('unknown-profile', encode(rows), 'ALLOCATOR_BUDGET_PROFILE', 'unknown')
    attempt('legacy-profile', encode(rows), 'ALLOCATOR_POPULATION', None)
    invalid_crc = encode(rows).replace(b'schema=1', b'schema=2', 1)
    attempt('wire-crc', invalid_crc, 'ALLOCATOR_CRC')
    # Legacy record shape remains explicitly distinct, with the original oracle.
    legacy = copy.deepcopy(rows[:-1])
    for worker in legacy[:n]:
        del worker['barrier_ns']
    cache.validate(cache.decode(encode(legacy).decode().splitlines()), n, topology, capacity=n)
    return dict(status='PASS_ALLOCATOR_BUDGET_RECORD_CONTROLS', positive=positive,
                deferred=exported, refused=refused, raw_sha256=sha(raw),
                command_sha256=sha(segment), workers=n, rounds=1024,
                legacy_shape_checked=True, guest_boots=0)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--native', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    result = controls(args.native)
    with args.output.open('x') as stream:
        stream.write(json.dumps(result, indent=2) + '\n')
    print(json.dumps(dict(status=result['status'], workers=result['workers'],
                         refused=len(result['refused']), budget=result['positive'])))
