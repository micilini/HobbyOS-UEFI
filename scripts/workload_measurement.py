"""Explicit W1 lock window and lossless post-window event wire format.

The CRC is checked on original bytes before this decoder. Expanded records
are inputs to the source-bound semantic reader, never replacement raw logs.
"""
import hashlib
import re
from serial_workload_control import require

PROFILE = 'lock-window-v1'
MARKER = '[WORKLOAD_MEASURE] schema=1 profile=lock-window-v1 events=hex4 batches=per-worker-cpu'
FIELDS = ('kind', 'task_id', 'lifecycle', 'wait_generation', 'wake_sequence',
          'slot', 'ns', 'aux', 'valid')
WIDTHS = (32, 64, 64, 64, 64, 32, 64, 32, 32)


def decode(lines):
    require(lines.count(MARKER) == 1 and
            sum('[WORKLOAD_MEASURE]' in s for s in lines) == 1,
            'WORKLOAD_MEASUREMENT_PROFILE')
    require(not any('[CONCURRENCY][EVENT]' in s for s in lines),
            'WORKLOAD_MIXED_EVENT_ENCODING')
    sessions = [s for s in lines if s.startswith('[CONCURRENCY][SESSION] ')]
    require(len(sessions) == 1, 'WORKLOAD_PACKED_SESSION')
    count_field = re.findall(r'\bevents=([0-9]+)\b', sessions[0])
    require(len(count_field) == 1 and 0 < int(count_field[0]) <= 65536,
            'WORKLOAD_PACKED_POPULATION')
    total = int(count_field[0])
    result, groups, count = [], 0, 0
    for line in lines:
        if '[CONCURRENCY][EVENTSHEX]' not in line:
            result.append(line)
            continue
        match = re.fullmatch(r'\[CONCURRENCY\]\[EVENTSHEX\] first=(0|[1-9][0-9]*) '
                             r'count=([1-4]) samples=([0-9a-f,;]+)', line)
        require(match is not None, 'WORKLOAD_PACKED_RECORD')
        first, number = int(match[1]), int(match[2])
        require(first == count and number == min(4, total-count) and first < total,
                'WORKLOAD_PACKED_SEQUENCE')
        samples = match[3].split(';')
        require(len(samples) == number, 'WORKLOAD_PACKED_GROUP')
        for sample in samples:
            cells = sample.split(',')
            require(len(cells) == len(FIELDS), 'WORKLOAD_PACKED_FIELDS')
            values = []
            for cell, width in zip(cells, WIDTHS):
                require(re.fullmatch(r'0|[1-9a-f][0-9a-f]*', cell) is not None and
                        len(cell) <= width//4, 'WORKLOAD_PACKED_INTEGER')
                values.append(int(cell, 16))
            result.append('[CONCURRENCY][EVENT] sequence=' + str(count) + ' ' +
                          ' '.join(f'{field}={value}' for field, value in zip(FIELDS, values)))
            count += 1
        groups += 1
    require(count == total, 'WORKLOAD_PACKED_INCOMPLETE')
    return result, dict(profile=PROFILE, codec='absolute-hex-nine-fields-four-events-v1',
                        events=count, groups=groups,
                        decoded_records_sha256=hashlib.sha256('\n'.join(result).encode()).hexdigest())


def window(lines, generation, source, workers, names, *, pending_source=None, pending_source_id=None):
    import bare_metal_v2 as V
    import lock_validator_evidence as L
    require((pending_source is None) == (pending_source_id is None), 'WORKLOAD_PENDING_ARGUMENTS')
    bound = 0
    if pending_source is not None:
        from workload_pending_policy import qualify
        bound = qualify(pending_source, pending_source_id)['task_state_entries']
    lines = L.atomic_lines(lines, '[LOCK_STAT]', ('[SNAPSHOT]', '[CLASS]', '[END]'))
    starts = [i for i, s in enumerate(lines) if s.startswith('[LOCK_STAT][SNAPSHOT] ')]
    ends = [i for i, s in enumerate(lines) if s.startswith('[LOCK_STAT][END] ')]
    require(len(starts) == len(ends) == 2 and starts[0] < ends[0] < starts[1] < ends[1],
            'WORKLOAD_OUTER_STATISTICS_BOUNDARIES')
    snapshots = [L.statistics(lines[a:b+1], expected_names=names) for a, b in zip(starts, ends)]
    require(sum('[LOCK_STAT]' in s for s in lines) ==
            sum(sum('[LOCK_STAT]' in s for s in lines[a:b+1]) for a, b in zip(starts, ends)),
            'WORKLOAD_EXTRA_LOCK_STATISTICS')
    result = V.window(lines, generation, source, *snapshots, workers,
                      required_class='cpu-runqueue' if 'cpu-runqueue' in names else 'scheduler',
                      task_state_bound=bound)
    result['outer_snapshots'] = snapshots
    result['authority'] = ('Valid observed lock samples only; unavailable/invalid counts retained; '
                           'HPET sampling is not extrapolated. Batch endpoints count completed '
                           'work per worker/CPU, not continuous residency. Paired timing authority '
                           'additionally requires the frozen physical environment and clock evidence.')
    return result


def isolated_window(lines, generation, source, workers, names, *, pending_source=None, pending_source_id=None):
    """Do not import current semantic modules into a historical reader process."""
    import json
    from pathlib import Path
    import subprocess
    import sys
    payload = dict(lines=lines, generation=generation, source=source, workers=workers, names=names)
    require((pending_source is None) == (pending_source_id is None), 'WORKLOAD_PENDING_ARGUMENTS')
    if pending_source is not None:
        payload.update(pending_source=str(pending_source), pending_source_id=pending_source_id)
    process = subprocess.run([sys.executable, '-B', str(Path(__file__).resolve()), '--window-from-stdin'],
                             input=json.dumps(payload), text=True, capture_output=True, timeout=60)
    require(process.returncode == 0, 'WORKLOAD_WINDOW_REPLAY ' + process.stderr[-3000:])
    return json.loads(process.stdout)


if __name__ == '__main__':
    import json
    import sys
    require(sys.argv[1:] == ['--window-from-stdin'], 'WORKLOAD_WINDOW_ARGUMENTS')
    args = json.load(sys.stdin)
    fields = {'lines', 'generation', 'source', 'workers', 'names'}
    require(set(args) in (fields, fields | {'pending_source', 'pending_source_id'}),
            'WORKLOAD_WINDOW_INPUT_FIELDS')
    print(json.dumps(window(**args), sort_keys=True))
