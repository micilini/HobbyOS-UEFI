"""Closed queue workload, per-command linkage and causal guest controls."""
import copy
import json
import re
import zlib

import load_balance_records
import memory_evidence as E
import per_cpu_evidence as V
import timer_base_records

ITERATIONS = 2000
IDENTITY = 'seq run slot apic physical generation task life acquisitions'.split()
TOTAL = ('seq run lock generation admitted pending published linked waited promoted '
         'signalled returned direct acquired releasing invalid unmasked pin_errors drained status').split()


def roles():
    out = []
    for timer in timer_base_records.roles():
        n = timer['cpus']
        extra = []
        if timer['name'] == 'parallel-1':
            extra = ['locktest progress 8 9000', 'accounttest clock-smp 32 1000000']
        if n == 24:
            extra = ['locktest progress 24 1000', 'locktest progress 24 2000']
        commands = [*timer['commands'][:3], f'locktest queue {n} {ITERATIONS}', *extra,
                    *timer['commands'][3:]]
        out.append(dict(timer, profile='queue-xapic' if timer['profile']=='timer-xapic' else 'normal',
                        commands=commands, iterations=ITERATIONS))
    return out


def check(condition, reason):
    E.require(condition, 'QUEUE_'+reason)


def records(lines):
    result = []
    for line in lines:
        if '[LOCKTEST][IDENTITY]' not in line and '[LOCKTEST][QUEUE]' not in line:
            continue
        body, sep, crc = line.rpartition(' crc=')
        check(sep and re.fullmatch('[0-9a-f]{8}', crc) and
              zlib.crc32(body.encode('ascii')) == int(crc,16), 'CRC')
        parts = body.split()
        tag = parts.pop(0)
        check(tag in ('[LOCKTEST][IDENTITY]', '[LOCKTEST][QUEUE]'), 'TAG')
        keys = TOTAL if tag == '[LOCKTEST][QUEUE]' else IDENTITY
        check([item.partition('=')[0] for item in parts] == keys, 'FIELDS')
        row = {}
        for item in parts:
            name, sep, value = item.partition('=')
            check(sep and re.fullmatch('0|[1-9][0-9]*', value) and int(value)<1<<64, 'VALUE')
            row[name] = int(value)
        result.append(row)
    return result


def validate(rows, progress, topology):
    n = len(topology)
    check(len(rows)==n+1 and list(rows[-1])==TOTAL and
          all(list(row)==IDENTITY for row in rows[:-1]), 'POPULATION')
    total = rows[-1]
    check(total['run'] and total['lock'] and total['lock']%4==0 and total['generation'] and
          all(row['seq']==i+1 and row['run']==total['run'] and
              row['generation']==total['generation'] for i,row in enumerate(rows)), 'SERIES')
    owners = set()
    for i, row in enumerate(rows[:-1]):
        check(row['apic']==row['physical']==topology[i][0] and row['slot']==i, 'APIC')
        key = row['task'],row['life']
        check(min(key)>0 and key not in owners and row['acquisitions']==ITERATIONS, 'TASK')
        owners.add(key)
    check(total['drained']==total['status']==1 and
          not any(total[k] for k in ('pin_errors','unmasked','invalid','direct')), 'BOUNDARY')
    check(total['admitted']==total['acquired']==total['releasing']==n*ITERATIONS, 'ACQUISITIONS')
    check(total['published']==total['returned'] and
          total['linked']==total['promoted']==total['signalled'] and
          total['waited']<=total['linked']<=total['published'] and
          total['pending']+total['published']<=total['admitted'], 'HANDOFF')
    check(progress['max_queue_distance']==n-1 and (
          (n==1 and not (total['published'] or total['pending'] or progress['contended'])) or
          (n>1 and total['pending'] and total['waited']>=n-3)), 'REAL_WAIT')
    return owners


def controls(rows, progress, topology):
    cases = [('seq','SERIES'), ('physical','APIC'), ('generation','SERIES'),
             ('acquired','ACQUISITIONS'), ('returned','HANDOFF'), ('signalled','HANDOFF'),
             ('unmasked','BOUNDARY'), ('pin_errors','BOUNDARY'), ('drained','BOUNDARY')]
    if len(topology)>=4:
        cases += [('waited','REAL_WAIT')]
    rejected = {}
    for key, reason in cases:
        edited = copy.deepcopy(rows)
        row = edited[0 if key in IDENTITY else -1]
        row[key] = 0 if key=='waited' else row[key]^1
        try:
            validate(edited, progress, topology)
        except ValueError as error:
            check(str(error)=='QUEUE_'+reason, 'NEGATIVE_CAUSE')
            rejected[key]=str(error)
        else:
            raise ValueError('QUEUE_EDIT_SURVIVED_'+key)
    return rejected


def observation(envelope, role, extract, directory):
    frames, serial = envelope['commands'], envelope['serial']
    topology, n = envelope['topology'], role['cpus']
    check([f['payload'] for f in frames]==role['commands'] and
          all(f['handler_status']==0 and f['checksum_verified'] and f['deadline_seconds']==180 and
              f['vm_id']==envelope['identity']['vm_id'] for f in frames), 'HANDLER')
    lines = serial.splitlines()
    segment = extract(lines,frames[3])
    rows = records(segment)
    check(len(rows)==serial.count('[LOCKTEST][IDENTITY]')+serial.count('[LOCKTEST][QUEUE]'),
          'BOUNDARY_ROWS')
    verifier = V.module('verify-lock-progress')
    progress = verifier.parse_progress('\n'.join(segment),n,ITERATIONS)
    owners = validate(rows, progress, topology)
    witnesses = load_balance_records.retirement(segment, owners, n)
    historic = []
    for frame in frames[4:-2]:
        payload = frame['payload']
        if payload.startswith('locktest progress '):
            historic.append(verifier.parse_progress('\n'.join(extract(lines,frame)),n,
                                                     int(payload.split()[-1])))
    timer = next(t for t in timer_base_records.roles() if t['name']==role['name'])
    # One boot and the same frames. These checks confer no timer campaign credit.
    bundled = dict(envelope, commands=frames[:3]+frames[-2:])
    integration = timer_base_records.observation(bundled, timer, extract, directory)
    return dict(rows=rows, progress=progress, controls=controls(rows,progress,topology),
                retirement=witnesses, command_crc=frames[3]['crc32'], legacy_progress=historic,
                integration=integration, comparative_timing=False)
