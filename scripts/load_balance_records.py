"""Physical task observations, guest topology and bounded demand. No new boots on replay."""
import collections
import re
import zlib

import cpu_topology_evidence as topology
import cpu_topology_profiles as profiles
from global_class_records import record
from memory_evidence import require

SCHEMA = {
    'SUBJECT': 'role task life class mask first last locations rounds chunks work done',
    'SAMPLE': 'role task life slot apic count',
    'BATCH': 'donor receiver started converged stable_end renewed redistributed first second moves stable',
    'MOVE': 'task life source target before after load local tier due ns window occupied',
    'TRAFFIC': 'mixed mask start spread',
    'REFUSAL': 'task life busy slot due pending before after refs remaining samples local_busy',
    'ADMISSION': 'task life refused global excluded served normal',
    'PRIVATE': 'excluded_last mask chosen',
    'SIGNAL': 'task life wait last waker target tier offered cell consumed published deliveries',
    'RESULT': 'schema cpus x2 retired error status'
}
LIMIT_NS = 4_000_000_000
COMMANDS = ['cpu topology', 'taskdiag load-balance', 'taskdiag check', 'irq check']


def roles():
    return [dict(name=f'{name}-{trial}', accel=accel, cpus=n, geometry=model, repeat=trial,
                 profile='placement-xapic' if name == 'xapic' else 'normal',
                 commands=COMMANDS, authority='functional' if n == 24 else 'guest-monotonic')
            for name, accel, n, model, repetitions in (
                ('near', 'kvm', 8, 'intel-main', 3),
                ('fallback', 'tcg', 4, 'intel-no-leaves', 3),
                ('xapic', 'kvm', 4, None, 3),
                ('uniprocessor', 'kvm', 1, None, 3),
                ('broad', 'kvm', 24, None, 1))
            for trial in range(1, repetitions+1)]


def identity(row):
    return row['task'], row['life']


def groups(lines):
    out = collections.defaultdict(list)
    for line in lines:
        if '[BALANCE]' not in line:
            continue
        match = re.fullmatch(r'\[BALANCE\]\[([A-Z]+)\] (.+)', line)
        require(match and match[1] in SCHEMA, 'BALANCE_ROW_BOUNDARY')
        tag = match[1]
        out[tag].append(record(line, '[BALANCE]['+tag+'] ', SCHEMA[tag].split()))
    return out


def retirement(lines, owners, cpus):
    retired = {}
    requests = set()
    for line in lines:
        if '[STACK_GUARD][RETIRE]' not in line:
            continue
        body, sep, crc = line.rpartition(' crc=')
        require(line.startswith('[STACK_GUARD][RETIRE] ') and sep and
                re.fullmatch('[0-9a-f]{8}', crc) and zlib.crc32(body.encode()) == int(crc, 16),
                'BALANCE_RETIREMENT_CRC')
        parts = body.split()[1:]
        row = dict(item.split('=', 1) for item in parts)
        require(len(parts) == len(row) and set(row) == set((
            'slot generation task lifecycle base physical bytes request requested acknowledged status'
        ).split()), 'BALANCE_RETIREMENT_SCHEMA')
        key = int(row['task']), int(row['lifecycle'])
        if key not in owners:
            continue
        require(key not in retired and int(row['generation']) > 0 and int(row['request']) > 0
                and int(row['request']) not in requests and row['status'] == 'COMPLETE'
                and int(row['requested'], 16) == int(row['acknowledged'], 16) == (1 << cpus)-1
                and int(row['bytes']) == 16384, 'BALANCE_RETIREMENT_ACK')
        requests.add(int(row['request']))
        retired[key] = dict(row, crc=crc)
    require(set(retired) == owners, 'BALANCE_RETIREMENT_POPULATION')
    return list(retired.values())


def subjects(observed, participants, lines):
    smp = len(participants)>1
    pair = 12 if smp else 1
    ids = set(range(30)) if smp else {0, 1, *range(5, 11), *range(18, 30)}
    index = {r['role']: r for r in observed['SUBJECT']}
    require(sorted(ids) == [r['role'] for r in observed['SUBJECT']], 'BALANCE_SUBJECT_COUNT')
    owners = {identity(row) for row in index.values()}
    require(len({n for n, _ in owners}) == len(ids) and all(min(o)>0 for o in owners),
            'BALANCE_DISTINCT_OWNERS')
    samples = collections.defaultdict(dict)
    for row in observed['SAMPLE']:
        i, slot = row['role'], row['slot']
        require(i in ids and identity(row) == identity(index[i]), 'BALANCE_SAMPLE_IDENTITY')
        require(slot in participants and participants[slot][0] == row['apic'] and row['count'] > 0
                and slot not in samples[i], 'BALANCE_SAMPLE_APIC')
        samples[i][slot] = row['count']
    for i, row in index.items():
        if not i:
            mask = 0
        elif not smp:
            mask = 1
        elif i in (1, 4, 15, 17):
            mask = 8
        elif i in (2, 3, 11, 13, 14, 16):
            mask = 4
        else:
            mask = pair
        high = i in (14, 17, 25, 27, 29)
        require(row['mask'] == mask and row['class'] == int(not high) and row['done'] == 1,
                'BALANCE_CREATION_MASK')
        require(row['locations'] == topology.bitmap(samples[i]) and
                row['first'] in samples[i] and row['last'] in samples[i] and
                all(not mask or mask & 1 << slot for slot in samples[i]), 'BALANCE_ALLOWED_EXECUTION')
        rounds = row['rounds']
        expected = 2
        if i >= 18:
            require(rounds == 12 and row['chunks'] >= rounds and row['work'], 'BALANCE_SLEEP_LOAD')
            expected += rounds
        elif 2 <= i <= 10:
            require(rounds and row['work'] and (smp or rounds == 12), 'BALANCE_BATCH_LOAD')
            expected += rounds
        require(sum(samples[i].values()) == expected, 'BALANCE_PHYSICAL_CENSUS')
    for i, row in enumerate(observed['TRAFFIC']):
        group = range(18+6*i, 24+6*i)
        require(row['mixed'] == i and row['mask'] == pair and
                topology.bitmap(set().union(*(samples[k] for k in group))) == pair,
                'BALANCE_TRAFFIC_COVERAGE')
        require(0 < row['start'] < row['spread'] <= row['start'] + LIMIT_NS, 'BALANCE_TRAFFIC_LIMIT')
    return index, retirement(lines, owners, len(participants))


def inspect_moves(rows, index, peer_tier):
    batch, = rows['BATCH']
    require((batch['donor'], batch['receiver']) == (3, 2) and
            batch['moves'] == len(rows['MOVE']) == 3 and batch['stable'] >= 8,
            'BALANCE_OSCILLATION')
    previous = batch['started']
    require(0 < previous < batch['converged'] < batch['stable_end'] <= batch['renewed']
            < batch['redistributed'] and max(batch['converged']-previous,
            batch['stable_end']-batch['converged'], batch['redistributed']-batch['renewed'])
            <= LIMIT_NS, 'BALANCE_WINDOW')
    moving = {identity(index[i]): i for i in range(5, 11)}
    assigned = set()
    for number, event in enumerate(rows['MOVE']):
        k = moving.get(identity(event))
        require(k is not None and k not in assigned and (number == 2 or k < 9),
                'BALANCE_MOVER_IDENTITY')
        require((event['source'], event['target'], event['occupied']) == (3, 2, 1) and
                0 < event['before'] < event['after'] == event['before']+1 and
                event['load'] >= event['local']+2 and event['local'] >= (2, 3, 4)[number] and
                event['load'] >= (6, 5, 6)[number], 'BALANCE_OCCUPIED_MOVE')
        require(event['tier'] == peer_tier and event['due'] < 32 and
                event['due'] & 1 << peer_tier, 'BALANCE_PERIODIC_TRIGGER')
        low, high, window = ((batch['renewed'], batch['redistributed'], 3) if number == 2
                             else (previous, batch['converged'], 1))
        require(low <= event['ns'] <= high and event['window'] == window, 'BALANCE_MOVE_WINDOW')
        previous = event['ns']
        assigned.add(k)
        if number:
            members = set(range(5, 9 if number == 1 else 11))
            census = topology.bitmap({k-5+(8 if k in assigned else 0) for k in members})
            require(batch['first' if number == 1 else 'second'] == census and
                    all(index[k]['locations'] & (4 if k in assigned else 8) for k in members),
                    'BALANCE_CONVERGED_OWNERS')
    refuse, = rows['REFUSAL']
    require(1 <= refuse['samples'] == refuse['local_busy'] + 1 <= 32, 'BALANCE_DONOR_ATTEMPT')
    require(identity(refuse) == identity(index[5]) and refuse['busy'] == 1 and refuse['slot'] == 3
            and refuse['before'] == refuse['after'] > 0 and refuse['refs'] == refuse['remaining'] > 0
            and 0 < refuse['due'] == refuse['pending'] < 32 and refuse['due'] & 1 << peer_tier,
            'BALANCE_REFUSAL_CONSERVATION')


def signals(rows, index, domains):
    admission, = rows['ADMISSION']
    require(identity(admission) == identity(index[16]) and
            admission['refused'] == admission['served'] == admission['normal'] == 1 and
            admission['global'] == admission['excluded'] > 0, 'BALANCE_RESTRICTED_GLOBAL_CLASS')
    require(rows['PRIVATE'] == [dict(excluded_last=3, mask=4, chosen=2)], 'BALANCE_EXCLUDED_HISTORY')
    for i, wake in enumerate(rows['SIGNAL']):
        anchor = 3 if not i else 2
        tier = domains.get((anchor, 2), 4)
        target = 2 if tier < 4 or i else 3
        require(identity(wake) == identity(index[12+i]) and wake['wait'] == wake['deliveries'] == 1
                and wake['last'] == index[12+i]['first'] == anchor and wake['waker'] == 3,
                'BALANCE_SIGNAL_LIFETIME')
        require(wake['target'] == target == wake['published'] and
                wake['tier'] == domains.get((anchor, target), 4) and wake['offered'] in (0, 1)
                and (i or wake['offered'] == int(target != anchor)), 'BALANCE_SIGNAL_PREFERENCE')
        require(wake['cell'] == wake['consumed'] and bool(wake['cell']) == (target != 3),
                'BALANCE_SIGNAL_DELIVERY')


def decode(lines, participants, role, domains):
    rows = groups(lines)
    n = role['cpus']
    smp = n > 1
    for key, count in [('BATCH', 1), ('RESULT', 1), ('TRAFFIC', 2), ('SIGNAL', 2*smp),
                       ('PRIVATE', smp), ('REFUSAL', smp), ('ADMISSION', smp), ('MOVE', 3*smp)]:
        require(len(rows[key]) == count, 'BALANCE_POPULATION_'+key)
    result, = rows['RESULT']
    require(result['schema'] == result['retired'] == 1 and result['cpus'] == n and
            not result['error'] and result['x2'] in (0, 1) and
            (role['profile'] != 'placement-xapic' or not result['x2']), 'BALANCE_PROFILE')
    index, retired = subjects(rows, participants, lines)
    if smp:
        inspect_moves(rows, index, domains.get((2, 3), 4))
        signals(rows, index, domains)
    else:
        require(not any(rows['BATCH'][0].values()), 'BALANCE_UP')
    return dict(records=dict(rows), retirement=retired)


def observation(envelope, role, extract):
    from clocksource_evidence import boot
    frames, serial = envelope['commands'], envelope['serial']
    n, model = role['cpus'], role['geometry']
    require([f['payload'] for f in frames] == COMMANDS and
            all(f['handler_status'] == 0 for f in frames), 'BALANCE_HANDLER')
    clock = boot(serial, n)
    lines = serial.splitlines()
    raw = '\n'.join(extract(lines, frames[0]))
    proof = topology.verify(raw, n, geometry=profiles.GEOMETRIES.get(model))
    summary = proof['summary']
    participants = envelope['topology']
    require(proof['apic_ids'] == [participants[i][0] for i in range(n)], 'BALANCE_TOPOLOGY_APIC')
    domains = {}
    if summary['source']:
        for d in topology.records(raw)['DOMAIN']:
            if d['domain'] in (1, 2) and summary['cache_status']:
                continue
            for target in range(n):
                if d['bits'] & (1 << target):
                    key = d['slot'], target
                    domains[key] = min(domains.get(key, 4), d['domain'])
    if model == 'intel-main':
        require(summary['source'] and not summary['cache_status'] and
                domains.get((3, 2)) == 0 and any(
                    r['slot'] == 3 and r['domain'] in (1, 2) and r['bits'] & 4
                    for r in topology.records(raw)['DOMAIN']), 'BALANCE_POSITIVE_PEER')
    if model == 'intel-no-leaves':
        require(not summary['source'] and not domains, 'BALANCE_FALLBACK_AUTHORITY')
    body = extract(lines, frames[1])
    require(sum('[BALANCE]' in line for line in body) == sum('[BALANCE]' in line for line in lines),
            'BALANCE_COMMAND_BOUNDARY')
    data = decode(body, participants, role, domains)
    return dict(topology=proof, provider=clock['source'], epoch=clock['epoch'],
                controls=controls(body, participants, role, domains),
                comparative_timing=False, authority=role['authority'], **data)


def controls(body, participants, role, domains):
    """Corrupt copies of the real frame. Each edit must fail at its own predicate."""
    changes = [
        ('SAMPLE', 'life', 0, 'SAMPLE_IDENTITY'),
        ('SAMPLE', 'apic', 1 << 32, 'SAMPLE_APIC'),
        ('SAMPLE', 'count', 999999999, 'PHYSICAL_CENSUS'),
        ('SUBJECT', 'mask', 1, 'CREATION_MASK'),
        ('SUBJECT', 'locations', 0, 'ALLOWED_EXECUTION'),
        ('TRAFFIC', 'mask', 0, 'TRAFFIC_COVERAGE'),
        ('TRAFFIC', 'spread', 0, 'TRAFFIC_LIMIT'),
        ('RESULT', 'cpus', 0, 'PROFILE'),
    ]
    if role['cpus'] > 1:
        changes += [
            ('BATCH', 'stable', 7, 'OSCILLATION'),
            ('BATCH', 'first', 0, 'CONVERGED_OWNERS'),
            ('BATCH', 'renewed', 0, 'WINDOW'),
            ('MOVE', 'occupied', 0, 'OCCUPIED_MOVE'),
            ('MOVE', 'after', 0, 'OCCUPIED_MOVE'),
            ('MOVE', 'local', 1000, 'OCCUPIED_MOVE'),
            ('MOVE', 'life', 0, 'MOVER_IDENTITY'),
            ('MOVE', 'due', 0, 'PERIODIC_TRIGGER'),
            ('MOVE', 'window', 2, 'MOVE_WINDOW'),
            ('SIGNAL', 'target', 0, 'SIGNAL_PREFERENCE'),
            ('SIGNAL', 'offered', 2, 'SIGNAL_PREFERENCE'),
            ('SIGNAL', 'deliveries', 2, 'SIGNAL_LIFETIME'),
            ('SIGNAL', 'consumed', 1 << 62, 'SIGNAL_DELIVERY'),
            ('PRIVATE', 'chosen', 3, 'EXCLUDED_HISTORY'),
            ('REFUSAL', 'remaining', 0, 'REFUSAL_CONSERVATION'),
            ('REFUSAL', 'pending', 0, 'REFUSAL_CONSERVATION'),
            ('REFUSAL', 'slot', 2, 'REFUSAL_CONSERVATION'),
            ('REFUSAL', 'samples', 0, 'DONOR_ATTEMPT'),
            ('REFUSAL', 'local_busy', 32, 'DONOR_ATTEMPT'),
            ('ADMISSION', 'excluded', 0, 'RESTRICTED_GLOBAL_CLASS'),
        ]
    else:
        changes.append(('BATCH', 'moves', 1, 'UP'))
    detections = []
    for tag, field, value, cause in changes:
        edited = list(body)
        line = next(i for i, text in enumerate(edited) if text.startswith('[BALANCE]['+tag+'] '))
        edited[line] = re.sub(r' '+field+r'=[0-9]+\b', ' '+field+'='+str(value), edited[line])
        require(edited[line] != body[line], 'BALANCE_CONTROL_NO_CHANGE')
        try:
            decode(edited, participants, role, domains)
        except ValueError as error:
            require(str(error) == 'BALANCE_'+cause, 'BALANCE_CONTROL_CAUSE_'+field+' '+str(error))
            detections.append(dict(record=tag, field=field, value=value, cause=str(error)))
        else:
            raise ValueError('BALANCE_CONTROL_SURVIVED_'+field)
    return detections
