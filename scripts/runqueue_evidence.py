"""Independent arithmetic and identity checks over bounded guest queue records."""
import re
import copy
import memory_evidence as E
import per_cpu_evidence as V
import registry_accounting_evidence as R
import task_state_evidence as T

FIELDS = {
    'CPU': 'schema slot apic generation interactive normal reserved enqueued dequeued moved_in moved_out reservations committed cancelled handoffs current current_life idle idle_life',
    'SUMMARY': 'schema consistency status',
    'INDEPENDENCE': 'schema member slot task life before after operations overlap done',
    'ADMISSION': 'schema member attempts busy limit',
    'INDEPENDENT_RESULT': 'schema workers error terminal status',
}


def records(lines):
    result = {kind: [] for kind in FIELDS}
    for line in lines:
        if '[RUNQUEUE]' not in line:
            continue
        match = re.fullmatch(r'\[RUNQUEUE\]\[([A-Z_]+)\] (.*)', line)
        E.require(match and match[1] in FIELDS, 'RUNQUEUE_RECORD_KIND')
        row = {}
        for token in match[2].split():
            key, separator, value = token.partition('=')
            E.require(separator and key not in row, 'RUNQUEUE_RECORD_DUPLICATE')
            if key == 'status':
                E.require(value in ('PASS', 'FAIL'), 'RUNQUEUE_RECORD_STATUS')
            elif key == 'consistency':
                E.require(value == 'PER_QUEUE_LOCKED', 'RUNQUEUE_RECORD_CONSISTENCY')
            else:
                E.require(re.fullmatch(r'0|[1-9][0-9]*', value) and int(value) < 1 << 64,
                          'RUNQUEUE_RECORD_NUMBER')
                value = int(value)
            row[key] = value
        E.require(list(row) == FIELDS[match[1]].split() and row['schema'] == 1,
                  'RUNQUEUE_RECORD_SCHEMA')
        result[match[1]].append(row)
    return result


def census(lines, topology):
    raw = records(lines)
    E.require(len(raw['SUMMARY']) == 1 and raw['SUMMARY'][0]['status'] == 'PASS' and
              not raw['INDEPENDENCE'] and not raw['ADMISSION'] and not raw['INDEPENDENT_RESULT'] and
              [r['slot'] for r in raw['CPU']] == sorted(topology), 'RUNQUEUE_CENSUS_POPULATION')
    idles = set()
    for row in raw['CPU']:
        E.require(row['apic'] == topology[row['slot']][0] and
                  min(row[k] for k in ('current', 'current_life', 'idle', 'idle_life')) > 0,
                  'RUNQUEUE_CENSUS_IDENTITY')
        idle = row['idle'], row['idle_life']
        E.require(idle not in idles, 'RUNQUEUE_CENSUS_IDLE_UNIQUE')
        idles.add(idle)
        E.require(row['enqueued'] >= row['dequeued'] and
                  row['enqueued'] - row['dequeued'] == row['interactive'] + row['normal'] and
                  row['moved_in'] <= row['enqueued'] and row['moved_out'] <= row['dequeued'],
                  'RUNQUEUE_MEMBERSHIP_CONSERVATION')
        E.require(row['reservations'] == row['committed'] + row['cancelled'] + row['reserved'] and
                  row['reserved'] <= row['interactive'] + row['normal'], 'RUNQUEUE_RESERVATION_CONSERVATION')
        E.require(row['generation'] == 1 + sum(row[k] for k in
                  ('enqueued', 'dequeued', 'reservations', 'committed', 'cancelled')),
                  'RUNQUEUE_MUTATION_GENERATION')
    return dict(status='PASS', rows=raw['CPU'], consistency='PER_QUEUE_LOCKED',
                authority='Each row is one protected queue observation; different rows do not claim one global instant.')


def independence(lines, topology):
    raw = records(lines)
    E.require(not raw['CPU'] and not raw['SUMMARY'] and len(raw['INDEPENDENT_RESULT']) == 1 and
              [r['member'] for r in raw['INDEPENDENCE']] == [0, 1] and
              [r['member'] for r in raw['ADMISSION']] == [0, 1], 'RUNQUEUE_INDEPENDENT_POPULATION')
    result = raw['INDEPENDENT_RESULT'][0]
    E.require((result['workers'], result['error'], result['terminal'], result['status']) ==
              (2, 0, 1, 'PASS'), 'RUNQUEUE_INDEPENDENT_COMPLETION')
    rows = raw['INDEPENDENCE']
    E.require(len({r['slot'] for r in rows}) == 2 and
              all(r['slot'] in topology for r in rows) and
              len({(r['task'], r['life']) for r in rows}) == 2 and
              all(min(r['task'], r['life'], r['before']) > 0 for r in rows),
              'RUNQUEUE_INDEPENDENT_IDENTITY')
    E.require(all(r['operations'] == 32 and r['overlap'] == r['done'] == 1 and
                  r['after'] - r['before'] == 64 for r in rows), 'RUNQUEUE_INDEPENDENT_MUTATIONS')
    admission=raw['ADMISSION'];attempts=admission[0]['attempts']
    E.require(all(r['attempts']==attempts and r['limit']==8 and
                  0<=r['busy']<attempts<=8 for r in admission) and
              attempts-1<=sum(r['busy'] for r in admission)<=2*(attempts-1),
              'RUNQUEUE_INDEPENDENT_ADMISSION')
    return dict(status='PASS', rows=rows, result=result, admission=admission, operations=64,
                authority='Two prepared guest workers held distinct real queue locks concurrently; each performed 32 enqueue/dequeue pairs through the scheduler. This is not a throughput benchmark.')


def controls():
    """Independent small arithmetic fixtures, including overlapping row instants."""
    topology = {0: (17, 'BSP'), 1: (42, 'AP')}
    rows = [dict(schema=1, slot=slot, apic=apic, generation=16,
                 interactive=1, normal=1, reserved=1, enqueued=7, dequeued=5,
                 moved_in=2, moved_out=1, reservations=2, committed=1,
                 cancelled=0, handoffs=3, current=9, current_life=19,
                 idle=slot+1, idle_life=slot+11)
            for slot, (apic, _) in topology.items()]
    # 1 + 7 + 5 + 2 + 1 = 16; this oracle is separate from producer C.
    independent = [dict(schema=1, member=i, slot=i, task=i+30, life=i+40,
                        before=10, after=74, operations=32, overlap=1, done=1)
                   for i in range(2)]
    summary = dict(schema=1, consistency='PER_QUEUE_LOCKED', status='PASS')
    terminal = dict(schema=1, workers=2, error=0, terminal=1, status='PASS')
    admission=[dict(schema=1,member=i,attempts=1,busy=0,limit=8) for i in range(2)]

    def line(kind, row):
        return '[RUNQUEUE]['+kind+'] '+' '.join(k+'='+str(v) for k,v in row.items())
    def census_lines(values=rows):
        return [line('CPU', r) for r in values]+[line('SUMMARY', summary)]
    def independent_lines(values=independent, end=terminal, admissions=admission):
        return [line('INDEPENDENCE', r) for r in values]+[line('ADMISSION',r) for r in admissions]+[line('INDEPENDENT_RESULT', end)]
    positive = [census(census_lines(), topology), independence(independent_lines(), topology)]
    retried=[dict(schema=1,member=i,attempts=2,busy=i,limit=8) for i in range(2)]
    positive.append(independence(independent_lines(admissions=retried),topology))
    # The same current identity may appear in independently locked rows after
    # migration. Rejecting that alone would invent a globally atomic snapshot.
    E.require(rows[0]['current'] == rows[1]['current'], 'RUNQUEUE_FIXTURE_SCOPE')
    cases = []
    for field, value in (('slot', 3), ('apic', 0), ('current_life', 0),
            ('enqueued', 4), ('normal', 2), ('moved_in', 8), ('moved_out', 6),
            ('reservations', 3), ('reserved', 3), ('generation', 17), ('schema', 2)):
        changed = copy.deepcopy(rows); changed[0][field] = value
        cases.append(('census-'+field, census, census_lines(changed)))
    changed = copy.deepcopy(rows)
    changed[1]['idle'], changed[1]['idle_life'] = rows[0]['idle'], rows[0]['idle_life']
    cases.append(('duplicate-idle', census, census_lines(changed)))
    cases += [('missing-cpu', census, census_lines(rows[:1])),
              ('duplicate-cpu', census, census_lines(rows+rows[:1])),
              ('missing-summary', census, census_lines()[:-1]),
              ('duplicate-summary', census, census_lines()+census_lines()[-1:]),
              ('extra-field', census, [census_lines()[0]+' invented=1', *census_lines()[1:]]),
              ('duplicate-field', census, [census_lines()[0]+' slot=0', *census_lines()[1:]]),
              ('unsigned-overflow', census, [census_lines()[0].replace('generation=16', 'generation='+str(1<<64)), *census_lines()[1:]])]
    for field, value in (('slot', 0), ('task', 30), ('life', 0), ('before', 0),
                         ('after', 73), ('operations', 31), ('overlap', 0), ('done', 0)):
        changed = copy.deepcopy(independent); changed[1][field] = value
        if field == 'task': changed[1]['life'] = independent[0]['life']
        cases.append(('independent-'+field, independence, independent_lines(changed)))
    for field, value in (('workers', 1), ('error', 1), ('terminal', 0), ('status', 'FAIL')):
        end = dict(terminal); end[field] = value
        cases.append(('terminal-'+field, independence, independent_lines(end=end)))
    for field,value in (('member',0),('attempts',0),('busy',1),('limit',9)):
        changed=copy.deepcopy(admission);changed[1][field]=value
        cases.append(('admission-'+field,independence,independent_lines(admissions=changed)))
    for name,changed in (
            ('missing',admission[:1]),('duplicate',admission+admission[:1]),
            ('over-budget',[dict(r,attempts=9,busy=8) for r in admission]),
            ('missing-refusal',[dict(r,attempts=2) for r in admission])):
        cases.append(('admission-'+name,independence,independent_lines(admissions=changed)))
    rejected = []
    for name, decoder, lines in cases:
        try: decoder(lines, topology)
        except ValueError as error: rejected.append(dict(name=name, reason=str(error)))
        else: raise ValueError('RUNQUEUE_ORACLE_CONTROL_ACCEPTED: '+name)
    return dict(schema=1, status='PASS', positive=positive, negative_controls=rejected,
                negative_count=len(rejected), guest_boots=0)


def positive(directory, role):
    envelope = V.module('verify-device-mapping-cache').envelope(
        directory, role['commands'], role['cpus'], accel=role['accel'])
    foundation = V.module('verify-memory-observation').FOUNDATION
    lines = envelope['serial'].splitlines()
    _, bases = V.boot_binding(envelope['serial'], envelope['topology'], envelope['root'])
    owners = [slot for slot, (_, kind) in envelope['topology'].items() if kind == 'BSP']
    E.require(len(owners) == 1, 'RUNQUEUE_CLOCKEVENT_OWNER')
    censuses, simultaneous, state, registry = [], [], [], []
    preparation = {}
    for command in envelope['commands']:
        segment = foundation.transaction_segment(lines, command)
        payload = command['payload']
        if payload == 'taskdiag runqueues':
            censuses.append(census(segment, envelope['topology']))
        elif payload == 'taskdiag queue-independence':
            simultaneous.append(independence(segment, envelope['topology']))
        elif payload == 'taskdiag task-state':
            state.append(T.reconcile(segment, role['cpus'], owners[0]))
        elif payload == 'taskdiag registry-accounting':
            registry.append(R.reconcile(segment, role['cpus'], owners[0]))
        elif payload == 'taskdiag wake' and __import__('wake_current').enabled():
            V.module('scheduler-wake').decode(segment, role['cpus'])
        elif payload == 'taskdiag class-rule' and __import__('task_lifecycle_current').enabled():
            E.require(not preparation and command['sequence'] == 1 and
                      role['commands'][:2] == [payload, 'taskdiag wake'], 'WAKE_CLASS_POSITION')
            preparation['class_service'] = V.module('reschedule-ipi').class_observation(
                dict(envelope, commands=[command]), 'normal', role['accel'])
        elif payload.startswith(('cpulocal ', 'lockdiag ')):
            V.segment_proof(segment, payload, envelope['topology'], bases)
        elif payload == 'cpu topology':
            __import__('cpu_topology_evidence').verify('\n'.join(segment), role['cpus'])
        elif payload == 'clockdiag check':
            __import__('tsc_evidence').runtime(segment,
                __import__('clocksource_evidence').boot(envelope['serial'], role['cpus']))
        elif payload == 'ps':
            R.ps_snapshot(segment, role['cpus'])
        else:
            E.require(not foundation.evidence_errors(command, segment, role['cpus']), 'RUNQUEUE_NATIVE_COMMAND')
    E.require(len(censuses) == 2 and len(simultaneous) == len(state) == len(registry) == 1,
              'RUNQUEUE_FOCAL_POPULATION')
    for before, after in zip(censuses[0]['rows'], censuses[1]['rows']):
        E.require((before['slot'], before['apic'], before['idle'], before['idle_life']) ==
                  (after['slot'], after['apic'], after['idle'], after['idle_life']) and
                  all(after[k] >= before[k] for k in ('generation', 'enqueued', 'dequeued', 'moved_in',
                      'moved_out', 'reservations', 'committed', 'cancelled', 'handoffs')),
                  'RUNQUEUE_CENSUS_CONTINUITY')
    E.require(sum(r['moved_in'] for r in censuses[1]['rows']) > 0 and
              all(r['handoffs'] > 0 for r in censuses[1]['rows']), 'RUNQUEUE_GUEST_PROGRESS')
    return dict(status='PASS', identity=envelope['identity'], censuses=censuses,
                independence=simultaneous[0], task_state=state[0], registry_accounting=registry[0],
                ordinary_boot_credit=0, **preparation)
