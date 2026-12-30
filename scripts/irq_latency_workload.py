"""Check allocator workload records; this does not grant timing acceptance."""
import argparse
import json
from pathlib import Path

from irq_latency_evidence import records, index, number, require, U64

STACK_COVERAGE = 'targeted-stack-lifecycle-v1'


def stack_coverage(raw, cpus, contract, *, max_cpus=32):
    require(32 <= max_cpus <= 2048, 'targeted stack domain')
    first_task = 4*max_cpus
    require(contract in (None, STACK_COVERAGE), 'unknown stack coverage contract')
    declarations = raw.get('STACK_COVERAGE_METHOD', [])
    require(len(declarations) == int(contract == STACK_COVERAGE), 'stack coverage source/plan mismatch')
    if declarations:
        require(number(declarations[0], 'version') == 1 and
                number(declarations[0], 'cpus') == cpus and number(declarations[0], 'epoch') == 1,
                'stack coverage source method identity')
    if contract is None:
        require(not raw.get('STACK_COVERAGE') and not raw.get('STACK_COVERAGE_FAILURE'),
                'current stack coverage relabeled historical')
        return None
    require(not raw.get('STACK_COVERAGE_FAILURE'), 'incomplete targeted stack lifecycle')
    rows = index(raw.get('STACK_COVERAGE', []), ('cpu',))
    require(set(rows) == {(c,) for c in range(cpus)}, 'targeted stack CPU coverage')
    maxima = index([r for r in raw.get('MAXIMUM', []) if number(r, 'path') == 7], ('cpu',))
    require(set(maxima) == {(c,) for c in range(cpus)} and
            all(number(r, 'count') > 0 and number(r, 'invalid') == 0 for r in maxima.values()),
            'targeted stack has no actual enclosing observation')
    identities, stacks = set(), set()
    for (cpu,), row in rows.items():
        require(number(row, 'version') == 1 and row['status'] == 'PASS' and
                all(number(row, k) == cpu for k in ('before', 'after', 'child_cpu')) and
                number(row, 'worker_retired') == number(row, 'child_retired') == 1,
                'targeted stack placement/lifetime')
        for role in ('worker', 'child'):
            owner = (number(row, role), number(row, role+'_life'))
            stack = (number(row, role+'_slot'), number(row, role+'_generation'))
            require(all(owner) and owner not in identities and first_task <= stack[0] < first_task+1536 and
                    stack[1] > 0 and stack not in stacks, 'targeted stack owner reuse')
            identities.add(owner); stacks.add(stack)
    return dict(contract=contract, workers=cpus, children=cpus, retired=2*cpus)


def stack_coverage_lifetimes(serial, raw, cpus, contract, services, work_admitted, *, max_cpus=32):
    result = stack_coverage(raw, cpus, contract, max_cpus=max_cpus)
    if result is None:
        return None
    import re, zlib
    expected = {}
    for row in raw['STACK_COVERAGE']:
        for role in ('worker', 'child'):
            key = number(row, role), number(row, role+'_life')
            expected[key] = number(row, role+'_slot'), number(row, role+'_generation')
    retired = set()
    cutoff = serial.index('[IRQ_LATENCY][WORK_CUTOFF] ')
    for match in re.finditer(r'^\[STACK_GUARD\]\[RETIRE\] .*$', serial, re.M):
        body, sep, crc = match[0].rstrip('\r').rpartition(' crc=')
        require(sep and re.fullmatch('[0-9a-f]{8}', crc) and
                zlib.crc32(body.encode()) == int(crc, 16), 'targeted retirement CRC')
        row = dict(field.split('=', 1) for field in body.split()[1:])
        key = number(row, 'task'), number(row, 'lifecycle')
        if key not in expected:
            continue
        request = number(row, 'request')
        require(key not in retired and match.start() < cutoff and
                (number(row, 'slot'), number(row, 'generation')) == expected[key] and
                row['status'] == 'COMPLETE' and
                int(row['requested'], 16) == int(row['acknowledged'], 16) == (1 << cpus)-1 and
                0 < request <= work_admitted and request in services and
                number(services[request], 'operation') == 1 and number(services[request], 'status') == 0,
                'targeted retirement missing service or wrong lifetime/cutoff')
        retired.add(key)
    require(retired == set(expected), 'targeted retirement missing raw proof')
    positions = [m.start() for m in re.finditer(r'^\[IRQ_LATENCY\]\[STACK_COVERAGE\] ', serial, re.M)]
    require(len(positions) == cpus and all(p < cutoff for p in positions), 'targeted stack after measured cutoff')
    return result


def singleton(raw, kind):
    require(len(raw[kind]) == 1, 'workload singleton: ' + kind)
    return raw[kind][0]


def integrity_schedule(raw, workers, *, expected=None):
    terminal = singleton(raw, 'STRESS')
    keys = ('integrity_stride','integrity_phases')
    phased = any(k in terminal for k in keys)
    require(expected is None or expected == phased, 'integrity schedule differs from kernel')
    if not phased:
        require(not any('integrity_count' in row or 'integrity_at' in row for row in raw['WORKER']),
                'partial integrity schedule')
        return None
    require(tuple(terminal.get(k) for k in keys) == ('128','8'), 'integrity stride or phase count')
    rows = index(raw['WORKER'], ('index',))
    require(set(rows) == {(w,) for w in range(workers)}, 'integrity worker inventory')
    for w in range(workers):
        row = rows[(w,)]
        operations = range(8+16*(w%8), 1024, 128)
        require(row.get('integrity_count') == '8' and
                row.get('integrity_at') == ','.join(map(str, operations)),
                'incomplete or misplaced worker integrity checks')
    return dict(stride=128, phases=8, checks=8*workers)


def dma_schedule(raw, workers, *, expected=None):
    terminal = singleton(raw, 'STRESS')
    keys = ('dma_stride', 'dma_phases')
    phased = any(k in terminal for k in keys)
    require(expected is None or expected == phased, 'DMA schedule differs from kernel')
    if not phased:
        require(not any(k.startswith('dma_') for r in raw['WORKER_MAPPING'] for k in r),
                'partial DMA schedule')
        return None
    require(tuple(terminal.get(k) for k in keys) == ('64', '4'), 'DMA stride or phase count')
    require(integrity_schedule(raw, workers) is not None, 'missing companion integrity schedule')
    rows = index(raw['WORKER_MAPPING'], ('worker',))
    lifecycle = index(raw['WORKER'], ('index',))
    maxima = index([r for r in raw['API_ELAPSED'] if number(r, 'kind') == 2], ('worker',))
    require(set(rows) == set(lifecycle) == set(maxima) == {(w,) for w in range(workers)},
            'DMA worker inventory')
    intervals = []
    for w in range(workers):
        row, life, sample = rows[(w,)], lifecycle[(w,)], maxima[(w,)]
        operations = range(16 * (w % 4), 1024, 64)
        require(row.get('dma_count') == '16' and row.get('dma_at') == ','.join(map(str, operations)),
                'incomplete or misplaced worker DMA cycles')
        begin, end = number(row, 'dma_first_begin'), number(row, 'dma_first_end')
        require(number(life, 'start_ns') <= begin < end <= number(life, 'end_ns'),
                'first DMA lifetime outside worker')
        op = number(sample, 'operation')
        duration = number(sample, 'maximum_ns')
        require(op in operations and end-begin <= duration, 'DMA maximum operation or duration')
        if op == operations[0]:
            require((begin, end) == (number(sample, 'begin_ns'), number(sample, 'end_ns')),
                    'first DMA maximum endpoints')
        else:
            require(end <= number(sample, 'begin_ns') and end-begin < duration,
                    'inconsistent later DMA maximum')
        intervals.append((begin, end))
    overlaps = sum(a < d and c < b for i, (a, b) in enumerate(intervals)
                   for c, d in intervals[:i])
    return dict(stride=64, phases=4, cycles=16*workers, overlapping_first_pairs=overlaps)


def verify(raw, cpus, *, stack_contract=None, max_cpus=32):
    require(1 <= cpus <= 32, 'workload CPU count')
    coverage = stack_coverage(raw, cpus, stack_contract, max_cpus=max_cpus)
    workers = 2 * cpus
    expected = {(i,) for i in range(workers)}
    lifecycle = index(raw['WORKER'], ('index',))
    resources = index(raw['WORKER_RESOURCES'], ('worker',))
    mapping = index(raw['WORKER_MAPPING'], ('worker',))
    participation = index(raw['PARTICIPATION'], ('worker', 'cpu'))
    elapsed = index(raw['API_ELAPSED'], ('worker', 'kind'))
    require(set(lifecycle) == set(resources) == set(mapping) == expected,
            'worker lifecycle/resource coverage')
    schedule = integrity_schedule(raw, workers)
    dma = dma_schedule(raw, workers)
    require(set(participation) == {(w, cpu) for w in range(workers) for cpu in range(cpus)},
            'local payload CPU inventory')
    require(set(elapsed) == {(w, kind) for w in range(workers) for kind in range(3)},
            'API elapsed inventory')
    identities, touches, busy, api_maxima = set(), [0] * cpus, 0, []
    for w in range(workers):
        row = lifecycle[(w,)]
        identity = number(row, 'task'), number(row, 'lifecycle')
        require(all(identity) and identity not in identities, 'worker task identity')
        identities.add(identity)
        start, end = number(row, 'start_ns'), number(row, 'end_ns')
        require(start < end and number(row, 'operations') == 1024 and
                number(row, 'failed') == 0 and number(row, 'retired') == 1,
                'worker completion or retirement')
        require(number(row, 'overlap') <= 1024, 'worker overlap count')
        resource = resources[(w,)]
        require(resource['status'] == 'PASS', 'worker resource status')
        for prefix, amount in [('heap', 1024), ('frames', 1024), ('dma', 16 * 65536)]:
            require(number(resource, prefix + '_allocated') ==
                    number(resource, prefix + '_released') == amount,
                    'worker owned resource imbalance: ' + prefix)
        require(number(resource, 'views_acquired') == number(resource, 'views_released') == 16,
                'worker view lifetime count')
        admission = mapping[(w,)]
        require(number(admission, 'acquire_status') == number(admission, 'release_status') == 0,
                'worker mapping admission result')
        for key in ('acquire_busy', 'release_busy'):
            count = number(admission, key)
            require(count <= 16 * 1024, 'worker bounded admission count')
            busy += count
        local = [number(participation[(w, cpu)], 'local_payload_accesses') for cpu in range(cpus)]
        require(sum(local) == 1040, 'worker actual payload access count')
        touches = [a + b for a, b in zip(touches, local)]
        for kind in range(3):
            sample = elapsed[(w, kind)]
            begin, finish = number(sample, 'begin_ns'), number(sample, 'end_ns')
            operation = number(sample, 'operation')
            require(start <= begin < finish <= end and finish - begin == number(sample, 'maximum_ns'),
                    'API endpoint/duration identity')
            require(number(sample, 'count') == (16 if kind == 2 else 1024) and operation < 1024 and
                    (kind != 2 or dma is not None or operation % 64 == 0), 'API operation count/index')
            require(sample['authority'] == 'MONOTONIC_CLOCK' and
                    number(sample, 'includes_enabled_time') == 1, 'API elapsed authority')
            api_maxima.append(dict(worker=w, kind=kind, maximum_ns=finish-begin))
    require(all(touches), 'worker actual CPU participation missing')
    growth = singleton(raw, 'GROWTH')
    require(growth['status'] == 'PASS' and number(growth, 'request') == 34603008 and
            number(growth, 'headroom') == 134217728 and
            number(growth, 'eligible_frames') * 4096 >= 134217728 and
            number(growth, 'heap_after') > number(growth, 'heap_before'), 'actual heap growth/headroom')
    refusal = singleton(raw, 'REFUSALS')
    require(refusal['status'] == 'PASS' and all(number(refusal, key) == 1 for key in
            ('heap', 'dma32', 'dma_status', 'pmm')) and number(refusal, 'pmm_output') == U64,
            'allocation refusal changed result/output')
    fragmented = singleton(raw, 'FRAGMENTATION')
    require(fragmented['status'] == 'PASS' and number(fragmented, 'first') % 4096 == 0 and
            all(number(fragmented, key) == value for key, value in
                [('frames', 32), ('isolated_free', 16), ('request', 2), ('allocated', 0), ('output', U64)]),
            'fragmented constrained allocation result')
    mapped = singleton(raw, 'MAPPING')
    require(mapped['status'] == 'PASS' and number(mapped, 'completed') == number(mapped, 'required') == 192 and
            number(mapped, 'backing_released') == 1 and
            number(mapped, 'acquire_status') == number(mapped, 'release_status') == 0,
            'coordinator mapping lifetime completion')
    terminal = singleton(raw, 'STRESS')
    require(terminal['status'] == 'PASS' and number(terminal, 'created') == number(terminal, 'retired') == workers and
            int(terminal['participating'], 16) == int(terminal['required'], 16) == (1 << cpus)-1,
            'workload terminal inventory')
    return {'schema': 1, 'status': 'PASS', 'authority': 'ALLOCATOR_WORKLOAD_RECORD_CONSISTENCY',
            'timing_acceptance': False, 'workers': workers, 'heap_operations': workers*1024,
            'pmm_operations': workers*1024, 'dma_lifetimes': workers*16,
            'owned_view_lifetimes': 192+workers*16, 'payload_accesses_by_cpu': touches,
            'mapping_busy_returns': busy, 'api_elapsed_maxima': api_maxima,
            **({'integrity_schedule': schedule} if schedule else {}),
            **({'dma_schedule': dma} if dma else {}),
            **({'stack_coverage': coverage} if coverage else {}),
            'limits': ['Ticket contention and TLB audit require separate causal checks.',
                       'Candidate, command transport and host authority are checked by the campaign gate.']}


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('serial', type=Path)
    parser.add_argument('--cpus', type=int, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    result = verify(records(args.serial.read_text()), args.cpus)
    with args.output.open('x') as stream:
        json.dump(result, stream, indent=2)
        stream.write('\n')
    print(json.dumps({k: v for k, v in result.items() if k != 'api_elapsed_maxima'}))
