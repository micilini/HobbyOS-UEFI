#!/usr/bin/env python3
"""Replay W1 transport and unchanged current 32-batch workload contracts."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import bare_metal_v2 as V
import tsc_evidence as TSC
from serial_workload_control import envelope, require
import workload_measurement as M
import workload_grub_text


def replay(data, receipt, source_id, cpus, physical=False, event_capacity=32768,
           measurement_profile='legacy'):
    require(measurement_profile in ('legacy', M.PROFILE), 'WORKLOAD_MEASUREMENT_SELECTION')
    require(cpus == 24, 'WORKLOAD_READER_POPULATION')
    require(receipt['stage'] == 'DONE' and receipt['source_id'] == source_id and
            receipt['cpus'] == cpus and receipt['environment'] == ('physical' if physical else 'qemu'),
            'WORKLOAD_COLLECTION_RECEIPT')
    transport = envelope(data, source_id, cpus, receipt['requests'])
    require(transport == receipt['result'], 'WORKLOAD_ENVELOPE_REPLAY_DIFFERS')
    text, prelude = workload_grub_text.decode(data, receipt, source_id)
    lines = text.splitlines()
    require(measurement_profile != 'legacy' or
            not any('[WORKLOAD_MEASURE]' in line or '[WINDOW]' in line for line in lines),
            'WORKLOAD_UNSELECTED_MEASUREMENT_PROFILE')
    require(not any(token in line for line in lines for token in
                   ('[KERNEL][PANIC]', '[PANIC]', '[EXCEPTION]', '[ASSERT][FATAL]',
                    '[HARNESS][', '[MEASURE]', '[SERIAL_PROOF]', '@H2 ', '[IRQ_LATENCY]')),
            'WORKLOAD_FAULT_OR_MIXED_PROFILE')
    for marker in [f'[SMP][CAPACITY] detected={cpus} admitted={cpus} excluded=0 unreachable=0 limit=2048',
                   f'[IRQ][CPU_READY_SUMMARY] expected={cpus} ready={cpus} failed=0 waiting=0 deadline_us=10000000 abort=0',
                   f'[SCHED][BOOT] START_OK online={cpus} discovered={cpus} failed=0',
                   '[KERNEL] Entering Main Loop.']:
        require(sum(line.startswith(marker) for line in lines) == 1, 'WORKLOAD_BOOT_GATE ' + marker)
    topology = sorted((int(m[1]), int(m[2]), m[3]) for line in lines if
                      (m := re.match(r'^\[SMP\]\[CPU\] ONLINE slot=(\d+) apic=(\d+) role=(BSP|AP)\b', line)))
    require([row[0] for row in topology] == list(range(cpus)) and
            len({row[1] for row in topology}) == cpus, 'WORKLOAD_CPU_IDENTITIES')
    bsp, = [slot for slot, _, role in topology if role == 'BSP']
    os.environ.update(V.CONTRACTS)
    selection = V.clock(lines, [apic for _, apic, _ in topology], bsp, physical)
    if selection['source'] == 4:
        points = TSC.records(lines, '[TSC_POINT]')
        selection['cpus'] = [dict(cpu=row['cpu'], preparation=row,
                                  points=[p for p in points if p['cpu'] == row['cpu']])
                             for row in selection['native']['cpus']]
    workloads = []
    for index, stream in enumerate(transport['streams']):
        segment = data[stream['start']:stream['end']].decode('ascii').splitlines()
        if measurement_profile == M.PROFILE:
            segment, decoding = M.decode(segment)
        name = stream['command'].split()[1]
        reduced = V.BASELINE.reduce_workload(segment, name, cpus, True, 32,
                                             workload_event_capacity=event_capacity)
        V.BASELINE.reference_boot_binding(reduced, selection)
        require(reduced['functional_status'] == reduced['coverage_status'] == 'PASS',
                'WORKLOAD_FUNCTIONAL_COVERAGE ' + name)
        require(reduced['workers'] == (96, 4, 28)[index], 'WORKLOAD_WORKER_POPULATION')
        if index == 0:
            require(reduced['operations'] == 96 * 16777216, 'WORKLOAD_FIXED_WORK')
        if measurement_profile == M.PROFILE:
            require(reduced['session']['generation'] == index + 1, 'WORKLOAD_WINDOW_GENERATION')
            reduced['window'] = M.window(segment, index+1, reduced['session']['source'],
                                         reduced['worker_rows'], V.lock_validator_evidence.class_names())
            reduced['wire_decoding'] = decoding
        workloads.append(reduced)
    return dict(status='PASS_CURRENT_THREE_WORKLOADS_AND_REPLAY', schema=1,
                source_id=source_id, serial_sha256=hashlib.sha256(data).hexdigest(),
                serial_bytes=len(data), environment='physical' if physical else 'qemu',
                transport=transport, clock_qualification=selection, workloads=workloads,
                **({'event_capacity': event_capacity} if event_capacity != 32768 else {}),
                **({'measurement_profile': measurement_profile} if measurement_profile != 'legacy' else {}),
                **({'pre_command_serial': prelude} if prelude is not None else {}),
                authority='Current profile only; no paired historical comparison or C12 closure')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('serial', type=Path)
    parser.add_argument('--control-receipt', type=Path, required=True)
    parser.add_argument('--source-id', required=True)
    parser.add_argument('--cpus', type=int, default=24)
    parser.add_argument('--physical', action='store_true')
    parser.add_argument('--event-capacity', type=int, choices=(32768, 65536), default=32768,
                        help='Explicit source/build storage profile; never inferred from the log')
    parser.add_argument('--measurement-profile', choices=('legacy', M.PROFILE), default='legacy')
    args = parser.parse_args()
    result = replay(args.serial.read_bytes(), json.loads(args.control_receipt.read_text()),
                    args.source_id, args.cpus, args.physical, args.event_capacity, args.measurement_profile)
    print(json.dumps(result, indent=2))
