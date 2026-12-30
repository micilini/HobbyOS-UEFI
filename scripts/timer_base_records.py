"""Replay identity, claim, wake publication, resume and stack retirement."""
import collections
import json
import re
import zlib

import clocksource_evidence
import cpu_topology_evidence
import load_balance_records
import memory_evidence as E
from global_class_records import record

COMMANDS = ['cpu topology', 'taskdiag timer-bases', 'synctest timer-backlog',
            'taskdiag check', 'irq check']
FIELDS = {
    'WINDOW': 'bsp start until polls paused maintenance services',
    'TASK': 'role task life mask slot apic done cleanup',
    'WAIT': ('role number task life wait id generation mask arm arm_apic owner dispatch dispatch_apic '
             'target enqueue cell resume resume_apic assigned armed deadline due resumed reason result winner '
             'pins refs acquired released publications'),
    'LOCAL': ('slot ticks polls busy paused regressions maintenance services bsp_polls bsp_paused '
              'bsp_global bsp_services'),
    'MIGRATION': 'occupied migrated vacated',
    'LOCK': 'a b begin linked end held confirmed unlocked id generation callbacks',
    'CANCEL': ('owner actor apic pending pending_gen cancelled duplicate inflight active_gen entered '
               'attempt end seen claimed attempted returned late'),
    'CALLBACK': 'position id generation slot apic poll',
    'RESULT': 'schema cpus x2 subjects retired error status',
}


def roles():
    return [dict(name=f'{group}-{i}', cpus=n, accel=accel, repeat=i,
                 profile='timer-xapic' if group == 'xapic' else 'normal',
                 commands=COMMANDS, authority='functional' if n == 24 else 'guest-monotonic')
            for group, accel, n, count in [('parallel', 'kvm', 8, 3), ('emulated', 'tcg', 4, 3),
                                           ('xapic', 'kvm', 4, 3), ('uniprocessor', 'kvm', 1, 3),
                                           ('broad', 'kvm', 24, 1)]
            for i in range(1, count + 1)]


def check(condition, reason):
    E.require(condition, 'TIMER_BASE_' + reason)


def parse(lines):
    rows = collections.defaultdict(list)
    order = []
    run = None
    for line in lines:
        if '[TIMER_BASE]' not in line:
            continue
        body, sep, crc = line.rpartition(' crc=')
        check(sep and re.fullmatch('[0-9a-f]{8}', crc) and
              zlib.crc32(body.encode('ascii')) == int(crc, 16), 'CRC')
        match = re.fullmatch(r'\[TIMER_BASE\]\[([A-Z]+)\] (.+)', body)
        check(match and match[1] in FIELDS, 'SCHEMA')
        tag = match[1]
        row = record(body, '[TIMER_BASE][' + tag + '] ', ('seq run ' + FIELDS[tag]).split())
        check(row['seq'] == len(order)+1, 'SEQUENCE')
        if run is None:
            run = row['run']
        check(run and run == row['run'], 'RUN')
        rows[tag].append(row)
        order.append(tag)
    return rows, order


def decode(lines, topology, role, *, capacity=32, owner_bits=8):
    # Select a source-bound layout explicitly; never infer it from guest data.
    # Historical 32-slot captures keep their original tags and handle encoding.
    check((capacity, owner_bits) in ((32, 8), (2048, 16)), 'LAYOUT')
    rows, order = parse(lines)
    n = role['cpus']
    smp = n > 1
    check(set(topology) == set(range(n)), 'SLOTS')
    bsp, = [slot for slot in topology if topology[slot][1] == 'BSP']
    aps = sorted(set(topology) - {bsp})
    a, b = aps[:2] if smp else (bsp, bsp)
    mask = (1 << n) - 1
    expected = ['WINDOW'] + ['TASK', 'WAIT', 'LOCAL']*n + ['TASK']
    if smp:
        expected += ['TASK', 'TASK', 'WAIT', 'WAIT', 'MIGRATION', 'TASK', 'TASK', 'LOCK']
    check(order == expected + ['CANCEL'] + ['CALLBACK']*17 + ['RESULT'], 'POPULATION')
    final, = rows['RESULT']
    check(final['schema'] == final['retired'] == 1 and final['cpus'] == n and
          not final['error'] and final['x2'] in (0, 1) and
          (role['profile'] != 'timer-xapic' or not final['x2']), 'PROFILE')
    window, = rows['WINDOW']
    check(window['bsp'] == bsp and window['polls'] and window['maintenance'] and
          window['services'] and window['start'] and
          window['until'] == (window['start'] + 4000 if smp else 0), 'WINDOW')
    tasks = {r['role']: r for r in rows['TASK']}
    owners = {(r['task'], r['life']) for r in rows['TASK']}
    check([r['role'] for r in rows['TASK']] == [*range(n), *range(capacity, capacity+(5 if smp else 1))] and
          len(owners) == len(tasks) == final['subjects'] and
          len({t for t, _ in owners}) == len(owners) and min(min(x) for x in owners) > 0,
          'SUBJECTS')
    masks = {i: 1 << i for i in range(n)}
    masks[capacity] = 1 << a
    if smp:
        origin = rows['WAIT'][n]['arm']
        check(origin in aps, 'MIGRATION_ORIGIN')
        masks.update({capacity+1: 1 << b, capacity+2: mask ^ (1 << bsp),
                      capacity+3: 1 << origin, capacity+4: 1 << bsp})
    for index, t in tasks.items():
        check(t['mask'] == masks[index] and t['slot'] in topology and
              t['mask'] & 1 << t['slot'] and t['apic'] == topology[t['slot']][0] and
              t['done'] == t['cleanup'] == 1, 'TASK')
    ids, generations = set(), set()

    def handle(owner, ident, generation):
        check(owner in topology and (ident & ((1 << owner_bits)-1)) == (generation >> (64-owner_bits)) == owner+1 and
              0 < ident >> owner_bits == generation & ((1 << (64-owner_bits))-1) and
              ident not in ids and generation not in generations, 'HANDLE')
        ids.add(ident)
        generations.add(generation)

    for i, w in enumerate(rows['WAIT']):
        index = i if i < n else capacity+2
        number = 1 if i <= n else 2
        t = tasks[index]
        check(w['role'] == index and w['number'] == number and
              (w['task'], w['life'], w['mask']) == (t['task'], t['life'], t['mask']) and
              w['wait'] == number, 'WAIT_IDENTITY')
        check(w['owner'] == w['arm'] == w['dispatch'] and w['owner'] in topology, 'OWNER')
        handle(w['owner'], w['id'], w['generation'])
        check(w['resume'] in topology and
              w['arm_apic'] == w['dispatch_apic'] == topology[w['owner']][0] and
              w['resume_apic'] == topology[w['resume']][0], 'APIC')
        check(w['target'] == w['enqueue'] and w['target'] in topology and
              w['mask'] & 1 << w['target'] and w['mask'] & 1 << w['resume'] and
              (w['target'] == w['owner'] or w['cell'] > 0), 'PUBLICATION')
        check(w['winner'] == w['result'] == w['pins'] == 1 and w['reason'] == 2 and
              w['refs'] == 0 and w['acquired'] == w['released'] == w['publications'] == number,
              'LIFETIME')
        check(window['start'] <= w['assigned'] <= w['armed'] <= w['deadline'] <= w['due'] <= w['resumed'] and
              w['deadline'] - w['assigned'] == (750 if i < n else 100), 'DEADLINE')
        if i < n:
            check(index == w['arm'] == w['target'] == w['resume'], 'SINGLETON')
            if index == bsp:
                check(w['due'] >= window['until'], 'BSP_RESUME')
            else:
                check(w['resumed'] < window['until'], 'AP_RESUME')
    check(max(w['armed'] for w in rows['WAIT'][:n]) < min(w['deadline'] for w in rows['WAIT'][:n]),
          'OVERLAP')
    for i, local in enumerate(rows['LOCAL']):
        check(i == local['slot'] and local['polls'] > 0 and local['regressions'] == 0 and
              local['ticks'] >= local['polls'] + local['busy'] + local['paused'], 'LOCAL')
        if i == bsp:
            check(local['maintenance'] >= local['services'] > 0 and
                  (local['paused'] > 0) == smp, 'MAINTENANCE')
        else:
            check(local['maintenance'] == local['services'] == local['paused'] == 0, 'GLOBAL_OWNER')
            check(local['bsp_polls'] == window['polls'] and local['bsp_paused'] > window['paused']
                  and local['bsp_global'] > window['maintenance'] and
                  local['bsp_services'] > window['services'], 'INDEPENDENCE')
    if smp:
        first, second = rows['WAIT'][n:]
        move, = rows['MIGRATION']
        check(first['arm'] != first['resume'] and
              first['armed'] <= move['occupied'] <= first['resumed'] <= move['migrated'] <= move['vacated'],
              'MIGRATION')
        check(second['owner'] == bsp and second['cell'] > 0 and
              second['armed'] >= first['resumed'] and second['enqueue'] != bsp, 'REMOTE')
        lock, = rows['LOCK']
        check((lock['a'], lock['b']) == (a, b) and
              lock['held'] == lock['confirmed'] == lock['unlocked'] == lock['callbacks'] == 1 and
              0 < lock['begin'] <= lock['linked'] <= lock['end'] < lock['begin'] + 2000, 'LOCK')
        handle(b, lock['id'], lock['generation'])
    cancel, = rows['CANCEL']
    handle(a, cancel['pending'], cancel['pending_gen'])
    handle(a, cancel['inflight'], cancel['active_gen'])
    check(cancel['owner'] == a and cancel['actor'] == b and cancel['apic'] == topology[b][0] and
          cancel['cancelled'] == cancel['late'] == 0 and cancel['duplicate'] == 2 and
          cancel['seen'] == cancel['claimed'] == cancel['attempted'] == cancel['returned'] == 1 and
          0 < cancel['entered'] <= cancel['attempt'] <= cancel['end'] < cancel['entered'] + 2000,
          'CANCEL')
    previous, poll = cancel['inflight'], 0
    for i, row in enumerate(rows['CALLBACK'], 1):
        handle(a, row['id'], row['generation'])
        check(row['slot'] == a and row['apic'] == topology[a][0] and row['position'] == i and
              row['id'] > previous and row['poll'] > poll, 'BACKLOG')
        previous, poll = row['id'], row['poll']
    wrong = sum(w['dispatch'] == bsp and w['owner'] != bsp for w in rows['WAIT'])
    check(not wrong, 'BSP_FOREIGN')
    return dict(records=dict(rows), ap_timeouts=sum(w['owner'] != bsp for w in rows['WAIT']),
                bsp_foreign=wrong, subjects=len(tasks), handles=len(ids),
                retirement=load_balance_records.retirement(lines, owners, n))


def identities(directory, participants):
    from stack_guard_evidence import verify_cpu_identity
    boot = json.loads((directory/'boot-receipt.json').read_bytes())
    qmp = [json.loads(s) for s in (directory/'vm-identity.jsonl').read_text().splitlines()]

    def answer(command, **args):
        requests = [m['message'] for m in qmp if m['direction'] == 'send' and
                    m['message'].get('execute') == command and m['message'].get('arguments', {}) == args]
        check(len(requests) == 1, 'QMP_REQUEST')
        replies = [m['message'] for m in qmp if m['direction'] == 'receive' and
                   m['message'].get('id') == requests[0]['id']]
        check(len(replies) == 1 and 'return' in replies[0], 'QMP_RESPONSE')
        return replies[0]['return']

    cpus = [dict(cpu_index=c['cpu-index'], qom_path=c['qom-path'], thread_id=c['thread-id'],
                 apic_id=answer('qom-get', path=c['qom-path'], property='apic-id'))
            for c in answer('query-cpus-fast')]
    check(cpus == boot['cpu_identity'], 'QMP_RECEIPT')
    verify_cpu_identity(cpus, boot['cpu_identity'], {i: v[0] for i, v in participants.items()})
    return cpus


def controls(body, participants, role, *, capacity=32, owner_bits=8):
    """Mutate copies of the real input. Keep CRC valid except in the CRC control."""
    changes = [('WAIT', 0, 'seq', 0, 'SEQUENCE'), ('WAIT', 0, 'run', 0, 'RUN'),
               ('TASK', 0, 'cleanup', 0, 'TASK'), ('WAIT', 0, 'life', 0, 'WAIT_IDENTITY'),
               ('WAIT', 0, 'wait', 0, 'WAIT_IDENTITY'), ('WAIT', 0, 'generation', 1, 'HANDLE'),
               ('WAIT', 0, 'owner', 77, 'OWNER'), ('WAIT', 0, 'dispatch', 77, 'OWNER'),
               ('WAIT', 0, 'dispatch_apic', 1 << 32, 'APIC'),
               ('WAIT', 0, 'resume_apic', 1 << 32, 'APIC'),
               ('WAIT', 0, 'enqueue', 77, 'PUBLICATION'), ('WAIT', 0, 'assigned', 0, 'DEADLINE'),
               ('WAIT', 0, 'due', 0, 'DEADLINE'), ('WAIT', 0, 'refs', 1, 'LIFETIME'),
               ('WAIT', 0, 'publications', 2, 'LIFETIME'), ('WAIT', 0, 'winner', 0, 'LIFETIME'),
               ('CANCEL', 0, 'seen', 0, 'CANCEL'), ('CANCEL', 0, 'attempt', 0, 'CANCEL'),
               ('CANCEL', 0, 'cancelled', 1, 'CANCEL'), ('CALLBACK', -1, 'position', 1, 'BACKLOG'),
               ('CALLBACK', 1, 'poll', 0, 'BACKLOG'), ('LOCAL', 0, 'polls', 0, 'LOCAL'),
               ('RESULT', 0, 'retired', 0, 'PROFILE')]
    if role['cpus'] > 1:
        peer = next(i for i, v in participants.items() if v[1] == 'AP')
        changes += [('WAIT', peer, 'dispatch', next(i for i,v in participants.items()
                                                   if v[1] == 'BSP'), 'OWNER'),
                    ('WAIT', -1, 'cell', 0, 'PUBLICATION'),
                    ('LOCK', 0, 'confirmed', 0, 'LOCK'), ('LOCK', 0, 'linked', 0, 'LOCK'),
                    ('MIGRATION', 0, 'occupied', 0, 'MIGRATION'),
                    ('LOCAL', peer, 'bsp_services', 0, 'INDEPENDENCE'),
                    ('LOCAL', peer, 'bsp_polls', 0, 'INDEPENDENCE'),
                    ('LOCAL', peer, 'maintenance', 1, 'GLOBAL_OWNER')]
    out = []

    def reject(lines, name, reason):
        try:
            decode(lines, participants, role, capacity=capacity, owner_bits=owner_bits)
        except ValueError as e:
            check(str(e) == reason, 'CONTROL_CAUSE_' + name + '_' + str(e))
            out.append(dict(edit=name, cause=reason))
        else:
            raise ValueError('TIMER_BASE_CONTROL_SURVIVED_' + name)

    def at(tag, index=0):
        return [i for i, line in enumerate(body) if line.startswith('[TIMER_BASE]['+tag+'] ')][index]

    for tag, index, field, value, cause in changes:
        edited = list(body)
        i = at(tag, index)
        text = re.sub(' '+field+r'=[0-9]+\b', ' '+field+'='+str(value), edited[i].rpartition(' crc=')[0])
        edited[i] = f'{text} crc={zlib.crc32(text.encode()):08x}'
        check(edited[i] != body[i], 'CONTROL_NO_CHANGE')
        reject(edited, f'{tag}[{index}].{field}={value}', 'TIMER_BASE_'+cause)
    i = at('WAIT')
    reject(body[:i]+body[i+1:], 'missing', 'TIMER_BASE_SEQUENCE')
    reject(body[:i+1]+body[i:], 'duplicate', 'TIMER_BASE_SEQUENCE')
    reject(body[:i]+[body[i]+'1']+body[i+1:], 'checksum', 'TIMER_BASE_CRC')
    reject([s for s in body if '[STACK_GUARD][RETIRE]' not in s],
           'missing retirement', 'BALANCE_RETIREMENT_POPULATION')
    return out


def drain_record(segment):
    fields = ('first_claims', 'first_active', 'passes', 'elapsed_ms', 'budget_ms', 'claims', 'active')
    prefix = '[SYNC][TIMER_DRAIN]'
    rows = [s for s in segment if prefix in s]
    check(len(rows) == 1, 'DRAIN_COUNT')
    match = re.fullmatch(re.escape(prefix) + ''.join(' '+name+r'=(0|[1-9][0-9]*)' for name in fields), rows[0])
    check(match and segment.index(rows[0]) < next(i for i, s in enumerate(segment)
          if '[SYNC][TIMER_BACKLOG]' in s), 'DRAIN_FRAME')
    row = dict(zip(fields, map(int, match.groups())))
    check(row['elapsed_ms'] < row['budget_ms'] == 10000, 'DRAIN_DEADLINE')
    check(not row['claims'] and not row['active'], 'DRAIN_TERMINAL')
    check(bool(row['passes']) == bool(row['first_claims'] or row['first_active']), 'DRAIN_PROGRESS')
    return row


def drain_controls(segment, row):
    index = next(i for i, s in enumerate(segment) if '[SYNC][TIMER_DRAIN]' in s)
    rejected = []
    for field, value, reason in (('claims', 2, 'TERMINAL'), ('active', 1, 'TERMINAL'),
                                 ('budget_ms', 10001, 'DEADLINE'), ('elapsed_ms', 10000, 'DEADLINE'),
                                 ('passes', int(not row['passes']), 'PROGRESS'), ('missing', 0, 'COUNT')):
        edited = list(segment)
        if field == 'missing':
            del edited[index]
        else:
            edited[index] = re.sub(' '+field+r'=\d+', ' '+field+'='+str(value), edited[index])
        try:
            drain_record(edited)
        except ValueError as error:
            check(str(error) == 'TIMER_BASE_DRAIN_'+reason, 'DRAIN_CONTROL_CAUSE')
            rejected.append(dict(edit=field, cause=str(error)))
        else:
            raise ValueError('TIMER_BASE_DRAIN_CONTROL_SURVIVED')
    return rejected


def observation(envelope, role, extract, directory):
    frames, serial = envelope['commands'], envelope['serial']
    participants, n = envelope['topology'], role['cpus']
    check([f['payload'] for f in frames] == COMMANDS and
          all(f['handler_status'] == 0 and f['checksum_verified'] and f['deadline_seconds'] == 180
              and f['vm_id'] == envelope['identity']['vm_id'] for f in frames), 'HANDLER')
    cpus = identities(directory, participants)
    clock = clocksource_evidence.boot(serial, n)
    lines = serial.splitlines()
    proof = cpu_topology_evidence.verify('\n'.join(extract(lines, frames[0])), n)
    check(proof['apic_ids'] == [participants[i][0] for i in range(n)], 'TOPOLOGY')
    body = extract(lines, frames[1])
    check(sum('[TIMER_BASE]' in s for s in body) == serial.count('[TIMER_BASE]'), 'BOUNDARY')
    segment = extract(lines, frames[2])
    backlog = [s for s in segment if '[SYNC][TIMER_BACKLOG]' in s]
    check(backlog == ['[SYNC][TIMER_BACKLOG] PASS old=8 new=8 callbacks=16 order_violations=0 '
                      'residual=0 active_tickets=0 late=0 errors=0 claimed_before=0 claimed_ready=8 '
                      'claimed_after=0'], 'ORIGINAL_BACKLOG')
    drain = drain_record(segment)
    check(serial.count('[SYNC][TIMER_DRAIN]') == 1 and drain['first_active'] <= n, 'DRAIN_BOUNDARY')
    if n == 8:
        for name in ('host-before.json', 'host-after.json'):
            state = json.loads((directory/name).read_bytes())
            check(state['guest_cpus'] == n and state['capacity_sufficient'], 'CAPACITY')
    data = decode(body, participants, role)
    return dict(topology=proof, cpus=cpus, provider=clock['source'], epoch=clock['epoch'],
                drain=drain, drain_controls=drain_controls(segment, drain),
                command_crc=frames[1]['crc32'], controls=controls(body, participants, role),
                comparative_timing=False, authority=role['authority'], **data)
