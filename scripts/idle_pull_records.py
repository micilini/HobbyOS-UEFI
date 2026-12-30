"""Causal proof of one quiet idle attempt, with peer load during the hold."""
from global_class_records import record, preparation
import memory_evidence as E

ORDER = 'smt l2 llc package smt_result l2_result llc_result package_result rank'.split()
PEER = 'slot apic task life pin rounds sum'.split()
PATH = ('schema source source_apic destination apic x2 producer producer_life idle idle_life '
        'task life wait generation quiet attempts local ready queue budget remaining pass '
        'selected selected_life membership moved detached previous assigned finished arrived '
        'arrived_life resumed running running_life loaded').split()
RESULT = ('ipi_before ipi_after returned timer_before timer_after accounting_before accounting_after '
          'received_before received_after lvt_before lvt_held lvt_restored initial divide drains '
          'masks restores rescue error status').split()


def decode(lines, topology, profile, accel):
    entries = [line for line in lines if '[PULL]' in line]
    count = len(topology)
    E.require(count in (4, 8) and len(entries) == count+2 and set(topology) == set(range(count)),
              'PULL_POPULATION')
    order = record(entries[0], '[PULL][ORDER] ', ORDER)
    peers = [record(line, '[PULL][PEER] ', PEER) for line in entries[1:-2]]
    path = record(entries[-2], '[PULL][PATH] ', PATH)
    result = record(entries[-1], '[PULL][RESULT] ', RESULT)
    background = preparation(lines, path)
    src, dst = path['source'], path['destination']
    E.require(src in topology and src != dst and topology[src][0] == path['source_apic'] and
              topology.get(dst) == (path['apic'], 'AP') and path['apic'] != path['source_apic'] and
              path['queue'] == src and path['resumed'] == dst, 'PULL_BINDING')
    E.require(path['x2'] in (0, 1) and (profile != 'reschedule-xapic' or
              (accel == 'kvm' and count == 4 and path['x2'] == 0)) and
              (profile != 'normal' or accel != 'kvm' or path['x2'] == 1), 'PULL_APIC_PROFILE')
    expected = [i for i in range(count) if i != dst]
    E.require([r['slot'] for r in peers] == expected and
              path['loaded'] == sum(1 << i for i in expected), 'PULL_LOAD_MEMBERS')
    for r in peers:
        E.require(r['apic'] == topology[r['slot']][0] and r['pin'] == 1 and
                  min(r[k] for k in ('task', 'life', 'rounds')) > 0, 'PULL_PEER_PROGRESS')
        if r['slot'] == src:
            E.require((r['task'], r['life']) == (path['producer'], path['producer_life']),
                      'PULL_PRODUCER_IDENTITY')
    E.require(len({path['idle'], path['task'], background['worker'],
                   *(r['task'] for r in peers)}) == count+2 and
              min(path[k] for k in ('idle', 'idle_life', 'task', 'life', 'wait', 'generation')) > 0,
              'PULL_UNIQUE_OWNERS')
    E.require(all((path[k], path[k+'_life']) == (path['task'], path['life'])
                  for k in ('selected', 'arrived', 'running')), 'PULL_TASK_IDENTITY')
    for key in ORDER[:4]:
        code, bits = order[key+'_result'], order[key]
        E.require(code in (0, 1, 2) and bits < 1 << count and
                  (bool(bits & (1 << dst)) if code == 0 else bits == 0), 'PULL_DOMAIN_AUTHORITY')
    def distance(slot):
        tier = next((i for i, k in enumerate(ORDER[:4]) if order[k] & (1 << slot)), 4)
        return tier, (slot-dst) % count
    rank = 1 + sorted(set(topology)-{dst}, key=distance).index(src)
    E.require(order['rank'] == rank, 'PULL_PROXIMITY_RANK')
    E.require(path['schema'] == 2 and path['quiet'] == path['ready'] == path['attempts'] == 1 and
              path['local'] == path['pass'] == 0 and path['budget'] == 3*count+1 and
              path['remaining'] == path['budget'] - count - rank - 1,
              'PULL_QUIET_ATTEMPT')
    E.require(path['membership'] == path['generation'] and path['moved'] == path['membership']+1 and
              path['detached'] == path['moved']+1 and path['finished'] == path['assigned'] ==
              path['previous']+1, 'PULL_MOVE_AND_HANDOFF')
    E.require(result['ipi_before'] == result['ipi_after'] == result['returned'] and
              all(result[k+'_before'] == result[k+'_after'] for k in ('timer', 'received', 'accounting')),
              'PULL_INTERRUPT_INTERVENED')
    E.require(result['lvt_before'] == result['lvt_restored'] == 0x20022 and
              result['lvt_held'] == 0x30022 and 0 < result['initial'] < 1 << 32 and
              result['divide'] & ~0xb == 0 and result['drains'] <= 8 and
              result['masks'] == result['restores'] == result['drains']+1 and
              result['rescue'] == result['error'] == 0, 'PULL_TIMER_RESTORE')
    return dict(order=order, peers=peers, path=path, result=result, preparation=background)


def controls():
    topology = {i: (11+13*i, 'BSP' if not i else 'AP') for i in range(4)}
    peers = [dict(zip(PEER, (i, topology[i][0], i+1, i+20, 1, 3, i+40), strict=True))
             for i in (0, 1, 3)]
    path = dict(zip(PATH, (2, 1, 24, 2, 37, 0, 2, 21, 5, 25, 8, 28, 1, 4, 1, 1, 0, 1,
                          1, 13, 5, 0, 8, 28, 4, 5, 6, 11, 12, 12, 8, 28, 2, 8, 28, 11),
                    strict=True))
    result = dict(zip(RESULT, (2, 2, 2, 13, 13, 8, 8, 7, 7, 0x20022, 0x30022, 0x20022,
                              5000, 3, 1, 2, 2, 0, 0, 'PASS'), strict=True))

    domains = dict(zip(ORDER, (4, 4, 15, 15, 0, 0, 0, 0, 3), strict=True))
    def observe(rows, values=domains):
        lines = ['[RESCHEDULE][PREPARE] before=1 after=2 worker=9 life=29 wait=7 parked=1']
        lines.append('[PULL][ORDER] '+' '.join(k+'='+str(v) for k, v in values.items()))
        for row, kind in zip(rows, ['PEER']*3+['PATH', 'RESULT'], strict=True):
            lines.append('[PULL]['+kind+'] '+' '.join(k+'='+str(v) for k, v in row.items()))
        return decode(lines, topology, 'reschedule-xapic', 'kvm')

    observe([*peers, path, result])
    # The same producer is first under a qualified non-circular SMT order.
    near = dict(domains, smt=6, l2=6, rank=1)
    observe([*peers, dict(path, remaining=7), result], near)
    for edited in [near, dict(domains, rank=1), dict(domains, smt_result=1),
                   dict(domains, llc_result=2), dict(domains, package=31)]:
        try:
            observe([*peers, path, result], edited)
        except ValueError:
            continue
        raise ValueError('PULL_ORDER_CONTROL')
    bad = [(0, 'task', 8), (0, 'pin', 0), (1, 'slot', 3), (2, 'rounds', 0)]
    bad += [(3, k, path[k]+1) for k in PATH if k not in ('idle', 'idle_life', 'wait')]
    bad += [(3, 'wait', 0), (3, 'idle', 8), (3, 'idle_life', 0)]
    bad += [(4, k, result[k]+1) for k in RESULT if k not in ('initial', 'divide', 'status')]
    bad += [(4, 'initial', 0), (4, 'divide', 4), (4, 'status', 'FAIL'), (4, 'unknown', 0)]
    failures = []
    for index, key, value in bad:
        test = [dict(row) for row in [*peers, path, result]]
        test[index][key] = value
        try:
            observe(test)
        except ValueError as exc:
            failures.append(dict(index=index, field=key, value=value, reason=str(exc)))
        else:
            raise ValueError('PULL_ACCEPTED_INVALID_RECORD '+key)
    return dict(status='PASS', positive=1, negatives=failures, guest_boots=0)
