"""Closed predicates for the two producer records and their shared Q hold."""
import re
import memory_evidence as E

MEMBER = ('index task life wait wake producer producer_life source source_apic destination apic '
          'cell generation request action drain slot ready status').split()
HOLD = ('schema holder holder_life lease staged overlap returned held released before after '
        'resumed x2 error barrier_error status').split()


def fields(line, keys):
    parts = [part.partition('=') for part in line.split()]
    E.require([k for k, _, _ in parts] == keys, 'REMOTE_WAKE_FIELD_SCHEMA')
    row = {}
    for key, eq, val in parts:
        E.require(eq and (val == 'PASS' if key == 'status' else
                          re.fullmatch('0|[1-9][0-9]*', val) and int(val) < 1 << 64),
                  'REMOTE_WAKE_FIELD_VALUE')
        row[key] = val if key == 'status' else int(val)
    return row


def decode(lines, topology, profile, accel):
    records = [s for s in lines if s.startswith('[REMOTE_WAKE]')]
    E.require(len(records) == 3 and records[2].startswith('[REMOTE_WAKE][RESULT] ') and
              all(s.startswith('[REMOTE_WAKE][MEMBER] ') for s in records[:2]), 'REMOTE_WAKE_RECORDS')
    hold = fields(records[2].split(' ', 1)[1], HOLD)
    members = [fields(line.split(' ', 1)[1], MEMBER) for line in records[:2]]
    E.require(hold['schema'] == hold['held'] == hold['released'] == 1 and
              min(hold[k] for k in ('lease', 'holder', 'holder_life')) > 0 and
              hold['staged'] == hold['overlap'] == hold['returned'] == hold['resumed'] == 3 and
              hold['error'] == hold['barrier_error'] == 0 and hold['before'] == hold['after'],
              'REMOTE_WAKE_HELD_INTERVAL')
    E.require(hold['x2'] in (0, 1) and (profile != 'reschedule-xapic' or hold['x2'] == 0) and
              (accel != 'kvm' or profile != 'normal' or hold['x2'] == 1), 'REMOTE_WAKE_APIC')
    target = members[0]['destination']
    for i, row in enumerate(members):
        E.require(row['index'] == i and row['generation'] == row['drain'] and
                  row['cell'] < 1536 and min(row[k] for k in
                  ('task','life','wait','wake','producer','producer_life','generation','request','ready')) > 0,
                  'REMOTE_WAKE_SUBJECT')
        E.require(row['destination'] == row['slot'] == target and
                  topology.get(target) == (row['apic'], 'AP') and
                  topology.get(row['source']) == (row['source_apic'], 'AP') and
                  row['source'] != target and row['apic'] != row['source_apic'], 'REMOTE_WAKE_ROUTE')
    E.require(all(len({m[k] for m in members}) == 2 for k in
                  ('cell', 'generation', 'source', 'source_apic', 'request')) and
              len({hold['holder'], *(m[k] for m in members for k in ('task','producer'))}) == 5 and
              len({hold['holder_life'], *(m[k] for m in members for k in ('life','producer_life'))}) == 5 and
              {m['action'] for m in members} == {2, 3}, 'REMOTE_WAKE_DISTINCT_PUBLISHERS')
    return dict(hold=hold, members=members)


def controls():
    topology = {1:(21,'AP'), 2:(25,'AP'), 3:(27,'AP')}
    rows = [dict(zip(MEMBER, [i,7+i,11+i,3,1,9+i,21+i,2+i,25+2*i,1,21,i,41+i,61+i,2+i,
                              41+i,1,8,'PASS'], strict=True)) for i in range(2)]
    rows.append(dict(zip(HOLD,[1,20,30,41,3,3,3,1,1,7,7,3,1,0,0,'PASS'],strict=True)))

    def render(i=-1, key='', value=0):
        return [('[REMOTE_WAKE][RESULT] ' if n == 2 else '[REMOTE_WAKE][MEMBER] ') +
                ' '.join(f'{k}={value if (i,key)==(n,k) else v}' for k,v in row.items())
                for n,row in enumerate(rows)]

    decode(render(),topology,'normal','kvm')
    failures = []
    for index, mutation in enumerate((dict(generation=99, slot=2, source_apic=1, task=8, life=12,
            action=3, cell=1, request=62, ready=0, status='FAIL'), dict(source=2, drain=41, index=0),
            dict(schema=2, held=0, returned=1, overlap=1, after=8, resumed=2, lease=0, barrier_error=1, x2=0))):
        for field, value in mutation.items():
            try:
                decode(render(index,field,value),topology,'normal','kvm')
            except ValueError as exc:
                failures.append(dict(row=index, key=field, reason=str(exc)))
            else:
                raise ValueError('REMOTE_WAKE_ACCEPTED_MUTATION ' + field)
    return dict(status='PASS',positive=1,negative=failures,guest_boots=0)
