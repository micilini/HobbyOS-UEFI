#!/usr/bin/env python3
"""Replay the 24-operation TX-only derivative, preserving the C12 reader."""
import argparse
import hashlib
import json
from pathlib import Path
import re

import allocator_budget_evidence as budget
import measurement_plan_profile as profile
import per_cpu_evidence
import serial_defer_evidence as serial
from numa_integration_current import contract, sha
from numa_verify import require

BASE_READER = '084b6ca2fc9facefa2631d22341f3cf341703fb9e042e6ac3190852e9259ca95'
PRODUCTION_LOG = 'eba92819e91ea0f69ae971073bd179b08c2f293f102e0938369e4556985d68a0'


def platform_reference(baseline, previous):
    require(sha(previous) == PRODUCTION_LOG, 'PHYSICAL_BASELINE_IDENTITY')
    checked = baseline.verify(previous.read_bytes(), 'production', '2f8250f144642c1a', True)
    return checked['boot']


def verify_topology(raw, boot, memory, previous=None):
    # The plan reads memory twice. Check the boot, first memory query and full
    # topology as one contiguous prefix, then reconcile both memory snapshots.
    marker = re.compile(rb'^\[MEASURE\]\[OP\] run=\d+ seq=5 command=clockdiag check\r\n', re.M)
    stop, = marker.finditer(raw)
    reader = per_cpu_evidence.module('numa_verify')
    name = 'c16-single-24'
    if previous is not None:
        require(all(previous[k] == boot[k] for k in
                    ('apics','bsp','ram_bytes','span_bytes','bitmap_bytes')), 'PHYSICAL_CENSUS')
        name = 'i9-12900k-compatibility'
        # Expected RAM comes from the accepted physical reference, not this boot.
        # Unexpected SRAT data requires a separate, declared-node verification.
        reader.PROFILES = {name: dict(cpus=24, mib=(previous['ram_bytes']+2**20-1)//2**20,
                                     memory=[], distance=[], cpu_nodes=[])}
    topology = reader.verify(raw[:stop.start()], name)
    require(raw.count(b'[NUMA][BEGIN]') == raw.count(b'[NUMA][END]') == 1, 'NUMA_BLOCK_COUNT')
    rows = [reader.fields(x.decode()) for x in re.findall(rb'^\[NUMA\]\[SUMMARY\] (.+)\r?$', raw, re.M)]
    require(len(rows) == 3 and rows[0] == rows[1] == rows[2], 'NUMA_SNAPSHOT_AGREEMENT')
    pools = re.findall(rb'^\[MEM\]\[RESERVES\] global_frames=(\d+) eligible_free=(\d+) '
                       rb'cached_frames=(\d+) clients=(\d+) eligible=(\d+) global_payload=(\d+) '
                       rb'cached_bytes=(\d+) headers=(\d+) cached_blocks=(\d+) registered=(\d+)\r?$',
                       raw, re.M)
    require(len(pools) == len(memory) == raw.count(b'[MEM][RESERVES]') == 2, 'RESERVE_SNAPSHOTS')
    for fields, summary in zip(pools, memory):
        free, eligible_free, cached, clients, eligible, payload, reserved, headers, blocks, registered = map(int, fields)
        require(eligible * 4096 == topology['managed_bytes'] and eligible == eligible_free + cached + clients
                and eligible_free <= free and (free + cached) * 4096 == summary['pmm_free'], 'PMM_SNAPSHOTS')
        require(payload + reserved + headers == summary['heap_free'] and
                blocks <= registered <= 24*4*8, 'HEAP_SNAPSHOTS')
    return topology


def verify(raw, source, previous=None):
    # Import a private reader instance. Its legacy allocator entry point takes
    # three arguments and knows nothing about the separate budget record.
    legacy = per_cpu_evidence.module('bare_metal_v2')
    require(sha(legacy.__file__) == BASE_READER, 'PLAN_READER_IDENTITY')
    binding = profile.verify(source, contract())
    reference = platform_reference(legacy, previous) if previous is not None else None
    receipt, segments = legacy.operations(raw)
    header = b'[MEASURE][OP] run=%d seq=10 command=alloctest cache\r\n' % receipt['run']
    require(raw.count(header) == 1 and raw.count(b'[DEFERRED_TX]') == 2, 'PLAN_SCOPE_COUNT')
    start = raw.index(header) + len(header)
    wire = raw[start:start+receipt['operations'][9]['bytes']]
    require(wire.decode('ascii').replace('\r\n','\n') == segments['alloctest cache'][0],
            'PLAN_SCOPE_BINDING')
    scope = serial.validate_scope(wire, session=1)
    require(wire.find(b'[ALLOCATOR]') >= scope['end'], 'PLAN_EXPORT_ORDER')
    account = {}
    validate = legacy.ALLOCATOR.validate

    def validate_export(rows, n, topology):
        require(not account and n == 24 and rows == legacy.ALLOCATOR.decode(
                wire.decode('ascii').splitlines()), 'PLAN_CACHE_BINDING')
        validate(rows, n, topology, capacity=n, budget_profile=budget.PROFILE)
        account.update(budget.validate(rows, n))
        op = receipt['operations'][9]
        require(op['begin_ns'] <= rows[-1]['prepare_begin'] <= rows[-1]['reap_end'] <=
                op['end_ns'], 'PLAN_BUDGET_ENVELOPE')
        require(rows[-2]['tag'] == '[ALLOCATOR][RESULT]', 'PLAN_ALLOCATOR_RESULT')
        account['result'] = rows[-2]

    legacy.ALLOCATOR.validate = validate_export
    result = legacy.verify(raw, 'selftest', profile.SOURCE_ID, previous is not None)
    require(account and result['plan'] == receipt and
            result['serial_sha256'] == hashlib.sha256(raw).hexdigest(), 'PLAN_REPORT')
    result['diagnostics']['cache'] = account.pop('result')
    result.update(allocator_budget=account, allocator_export=scope, derivative=binding,
                  topology=verify_topology(raw, result['boot'], result['memory'], reference),
                  previous_sha256=PRODUCTION_LOG if reference is not None else None)
    return result


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('serial', type=Path)
    parser.add_argument('source', type=Path)
    env = parser.add_mutually_exclusive_group(required=True)
    env.add_argument('--qemu', action='store_true')
    env.add_argument('--physical-reference', type=Path)
    args = parser.parse_args()
    print(json.dumps(verify(args.serial.read_bytes(), args.source, args.physical_reference),
                     indent=2, allow_nan=False))
