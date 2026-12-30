"""Bind a complete CPU census to one vector, drain, dispatch and resumed task."""
import re

import memory_evidence as E

CPU = 'slot apic task life class quantum pin sequence'.split()
SERVICE = 'schema last normal life prior settled census error status'.split()


def record(line, prefix, names):
    parts = [field.partition('=') for field in line.removeprefix(prefix).split()]
    E.require(line.startswith(prefix) and [k for k, _, _ in parts] == names, 'CLASS_RECORD_FIELDS')
    out = {}
    for key, sep, value in parts:
        E.require(sep and (value == 'PASS' if key == 'status' else
                          re.fullmatch('0|[1-9][0-9]*', value) and int(value) < 1 << 64),
                  'CLASS_RECORD_VALUE')
        out[key] = value if key == 'status' else int(value)
    return out


def decode(lines, topology, event):
    entries = [line for line in lines if '[CLASS]' in line]
    count = len(topology)
    E.require(count in (4, 8) and set(topology) == set(range(count)) and len(entries) == count+1,
              'CLASS_CENSUS_POPULATION')
    rows = [record(line, '[CLASS][CPU] ', CPU) for line in entries[:-1]]
    result = record(entries[-1], '[CLASS][SERVICE] ', SERVICE)
    source, target = event['source'], event['destination']
    E.require(result['schema'] == 1 and not result['error'] and
              result['census'] == (1 << count)-1 and result['settled'] == result['prior']+1,
              'CLASS_SERVICE_GENERATION')
    E.require({result['last'], source, target} <= set(topology) and
              len({result['last'], source, target}) == 3 and topology[target][1] == 'AP',
              'CLASS_THREE_DISTINCT_SLOTS')
    E.require(len({event['task'], *(r['task'] for r in rows)}) == count+1,
              'CLASS_SIMULTANEOUS_EXECUTION')
    for slot, row in enumerate(rows):
        normal = slot == target
        E.require((row['slot'], row['apic']) == (slot, topology[slot][0]) and
                  min(row['task'], row['life'], row['sequence']) > 0 and
                  row['class'] == int(normal) and row['pin'] == int(not normal) and
                  0 < row['quantum'] <= (20 if normal else 5), 'CLASS_OCCUPANCY')
    E.require((rows[source]['task'], rows[source]['life']) == (event['producer'], event['producer_life']) and
              (rows[target]['task'], rows[target]['life']) == (result['normal'], result['life']) and
              event['switch'] == rows[target]['sequence']+1, 'CLASS_HANDOFF_CONTINUITY')
    return dict(census=rows, service=result)


def controls():
    topology = {i: (9+17*i, 'BSP' if i == 0 else 'AP') for i in range(4)}
    event = dict(source=1, destination=2, task=8, producer=5, producer_life=15, switch=21)
    rows = [dict(zip(CPU, (i, topology[i][0], 4+i, 14+i, int(i == 2), 5, int(i != 2), 20),
                     strict=True)) for i in range(4)]
    service = dict(zip(SERVICE, (1, 0, 6, 16, 11, 12, 15, 0, 'PASS'), strict=True))

    def render(r, kind):
        return '[CLASS]['+kind+'] '+' '.join(k+'='+str(v) for k, v in r.items())

    def observe(census, proof):
        return decode([render(r, 'CPU') for r in census]+[render(proof, 'SERVICE')], topology, event)

    observe(rows, service)
    rejected = []
    for i, k, v in [(0, 'slot', 1), (0, 'class', 1), (1, 'life', 11), (1, 'pin', 0),
                    (1, 'quantum', 6), (2, 'pin', 1), (2, 'class', 0), (2, 'sequence', 19),
                    (2, 'apic', 2), (2, 'quantum', 21), (3, 'task', 4), (3, 'task', 8),
                    (4, 'schema', 2), (4, 'last', 1), (4, 'last', 2), (4, 'normal', 5),
                    (4, 'life', 15), (4, 'settled', 11), (4, 'prior', 10), (4, 'census', 7),
                    (4, 'error', 1), (4, 'status', 'FAIL'), (4, 'unknown', 1), (0, 'omit', 1)]:
        test = [dict(r) for r in [*rows, service]]
        if k == 'omit':
            del test[i]
        else:
            test[i][k] = v
        try:
            observe(test[:-1], test[-1])
        except ValueError as exc:
            rejected.append(dict(index=i, key=k, value=v, reason=str(exc)))
        else:
            raise ValueError('CLASS_ACCEPTED_BAD_RECORD '+k)
    baseline = '[RESCHEDULE][PREPARE] before=7 after=8 worker=20 life=30 wait=11 parked=1'
    preparation([baseline], event)
    for key, value in [('after=8', 'after=7'), ('worker=20', 'worker=5'), ('parked=1', 'parked=0'),
                       ('wait=11', 'wait=0'), ('life=30', 'life=0')]:
        try:
            preparation([baseline.replace(key, value)], event)
        except ValueError as exc:
            rejected.append(dict(key=key, value=value, reason=str(exc)))
        else:
            raise ValueError('CLASS_ACCEPTED_STALE_PREPARATION '+value)
    return dict(status='PASS', positive=2, negatives=rejected, guest_boots=0)


def preparation(lines, event):
    entries = [line for line in lines if '[RESCHEDULE][PREPARE]' in line]
    E.require(len(entries) == 1, 'CLASS_PREPARATION_POPULATION')
    proof = record(entries[0], '[RESCHEDULE][PREPARE] ', 'before after worker life wait parked'.split())
    E.require(proof['before'] < proof['after'] and proof['parked'] == 1 and
              min(proof[k] for k in ('worker', 'life', 'wait')) > 0 and
              proof['worker'] not in (event['task'], event['producer']), 'CLASS_BACKGROUND_WAIT')
    return proof
