"""Descriptive replay of serial calibration HPET publications on the same boot."""
from collections import Counter, defaultdict
import irq_latency_evidence as V

METHOD = 'smt-hpet-v1'
GUARDED = 'smt-hpet-guard-v3'
NONE = 2**32 - 1
IDENTITY = ('generation', 'source', 'apic', 'smt_shift', 'package_shift',
            'core', 'package', 'thread', 'peer')
KINDS = ('outside', 'endpoint', 'poll')


def verify(raw, topology, ready, *, expected):
    """Require the original probe and clock ledgers to have been checked first."""
    rows = raw.get('SIBLING', [])
    points = raw.get('ENTRY_CHECKPOINT', [])
    guards = raw.get('SIBLING_GUARD', [])
    if not expected:
        V.require(not rows and not guards and all('sibling' not in h for h in raw['PAIRING']) and
                  all('tag_before' not in p and 'tag_after' not in p for p in points),
                  'unexpected sibling evidence')
        return None
    method = METHOD if expected is True else expected
    V.require(method in (METHOD, GUARDED), 'unknown sibling ELF method')
    guarded = method == GUARDED
    cpus = len(topology)
    V.require(len(ready) == 1 and set(topology) == set(range(cpus)), 'sibling boot map')
    boot = ready[0]
    V.require(boot['schema'] == '1' and boot['reason'] == '0' and int(boot['cpus']) == cpus
              and boot['source'] in ('1', '2', '3') and V.number(boot, 'generation') > 0,
              'sibling boot summary')
    headers = V.index(raw['PAIRING'], ('role',))
    V.require(set(headers) == {(0,), (1,)} and all(h.get('sibling') == method and
              h.get('waiter') == 'hpet-pause-v1' for h in headers.values()), 'sibling method')
    slots = V.index(rows, ('role', 'cpu'))
    V.require(set(slots) == {(role, cpu) for role in (0, 1) for cpu in range(cpus)},
              'sibling coverage')
    guard = V.index(guards, ('role', 'cpu'))
    V.require(set(guard) == (set(slots) if guarded else set()), 'sibling guard coverage')
    if guarded:
        series = [{V.number(guard[r, c], 'series') for c in range(cpus)} for r in (0, 1)]
        V.require(all(len(s) == 1 for s in series) and
                  0 < min(series[0]) < min(series[1]) <= V.U64 and
                  all(g.get('limit') == '1000000' for g in guard.values()), 'sibling guard series')
    ids, cores, packages = {}, defaultdict(list), set()
    for cpu in range(cpus):
        current = {k: V.number(slots[0, cpu], k) for k in IDENTITY}
        V.require(all(V.number(slots[1, cpu], k) == current[k] for k in IDENTITY),
                  'sibling map changed')
        apic = current['apic']
        smt, package = current['smt_shift'], current['package_shift']
        V.require(apic == topology[cpu][0] and apic <= NONE and current['source'] in (1, 2)
                  and current['generation'] == V.number(boot, 'generation') and
                  0 <= smt <= package <= 31 and current['core'] == apic >> smt and
                  current['package'] == apic >> package and current['thread'] == apic % (1 << smt),
                  'sibling CPU identity')
        ids[cpu] = current
        cores[current['package'], current['core']].append(cpu)
        packages.add(current['package'])
    sources = {r['source'] for r in ids.values()}
    V.require(len({r['apic'] for r in ids.values()}) == cpus and
              (next(iter(sources)) if len(sources) == 1 else 3) == V.number(boot, 'source') and
              len(cores) == V.number(boot, 'cores') and len(packages) == V.number(boot, 'packages'),
              'sibling geometry')
    # Rebuild membership from each participant's own CPUID widths.
    # A shift can change the membership even when the local APIC is zero.
    for cpu, a in ids.items():
        for b in list(ids.values())[:cpu]:
            delta = a['apic'] ^ b['apic']
            for shift in ('smt_shift', 'package_shift'):
                joined = (delta >> a[shift]) == 0
                V.require(joined == ((delta >> b[shift]) == 0) and
                          (not joined or a[shift] == b[shift]), 'asymmetric sibling domain')
    for group in cores.values():
        V.require(len(group) <= 2, 'ambiguous sibling group')
        for cpu in group:
            peers = [i for i in group if i != cpu]
            V.require(ids[cpu]['peer'] == (peers[0] if peers else NONE), 'sibling relation')

    probes = V.index(raw['OVERHEAD'], ('role', 'index', 'probe'))
    checks = V.index(points, ('role', 'index', 'probe'))
    V.require(set(probes) == set(checks) ==
              {(r, i, j) for r in (0, 1) for i in range(64 * cpus) for j in range(4)},
              'sibling probe coverage')
    roles = []
    for role in (0, 1):
        endpoints = polls = reservations = 0
        final = {}
        reserved_probes = Counter()
        for cpu in range(cpus):
            item = slots[role, cpu]
            ep, pol, tag = (V.number(item, k) for k in ('endpoints', 'polls', 'tag'))
            reserved = V.number(guard[role, cpu], 'reservations') if guarded else 0
            V.require(item['invalid'] == '0' and tag <= V.U64 and
                      tag == 4 * (ep + pol + reserved), 'sibling final counter')
            reservations += reserved
            endpoints += ep
            polls += pol
            final[cpu] = tag
        V.require(endpoints == 128 * cpus == sum(r['role'] == str(role) and r['acquired'] == '1'
                                                for r in raw['REFERENCE']) and
                  polls == sum(V.number(w, 'polls') for w in raw['WINDOW'] if w['role'] == str(role)),
                  'sibling publication totals')
        counts = Counter()
        peaks, ordered = {}, defaultdict(list)
        for (r, i, j), p in probes.items():
            if r != role:
                continue
            c = checks[r, i, j]
            cpu = V.number(p, 'cpu')
            a, b = V.number(c, 'tag_before'), V.number(c, 'tag_after')
            V.require(c['cpu'] == p['cpu'] and c['sequence'] == p['sequence_after'],
                      'sibling probe identity')
            if cpu == NONE:
                V.require(p['valid'] == '0' and a == b == 0, 'sibling unarmed probe')
                counts['ineligible'] += 1
                continue
            V.require(cpu in ids, 'sibling observer CPU')
            peer = ids[cpu]['peer']
            if peer == NONE:
                V.require(a == b == V.U64, 'unexpected sibling on single thread')
                label = 'no_sibling'
            else:
                if guarded:
                    V.require(a == b < final[peer] and a % 4 == 3, 'sibling reservation interval')
                    reserved_probes[peer] += 1
                    label = 'reserved'
                else:
                    V.require(a <= b <= final[peer] and a % 4 != 3 and b % 4 != 3 and
                              (a == b or a // 4 != b // 4 or a % 4 == 0), 'sibling interval')
                    label = KINDS[a % 4] if a == b else 'transition'
                ordered[cpu].append((V.number(c, 'sequence'), a, b))
            if p['valid'] != '1':
                counts['ineligible'] += 1
                continue
            counts[label] += 1
            cost = (V.number(p, 'outer_end') - V.number(p, 'outer_begin') -
                    V.number(p, 'inner_end') + V.number(p, 'inner_begin'))
            if cpu not in peaks or cost > peaks[cpu]['cycles']:
                peaks[cpu] = dict(cpu=cpu, peer=peer if peer != NONE else None, cycles=cost,
                                  index=i, probe=j, label=label, before=a, after=b)
        for samples in ordered.values():
            samples.sort()
            V.require(all(u[0] < v[0] and (u[2] < v[1] if guarded else u[2] <= v[1])
                          for u, v in zip(samples, samples[1:])),
                      'sibling counter regression')
        if guarded:
            V.require(all(reserved_probes[cpu] == V.number(guard[role, cpu], 'reservations')
                          for cpu in range(cpus)), 'sibling reservation census')
        bases = [t for t in raw['TIMEBASE'] if V.number(t, 'role') == role]
        V.require(len(peaks) == len(bases) == cpus and all(
            peaks[V.number(t, 'cpu')]['cycles'] == V.number(t, 'overhead_max') for t in bases),
            'sibling peak reconstruction')
        roles.append(dict(role=role, endpoints=endpoints, polls=polls, counts=dict(counts),
                          peaks=[peaks[cpu] for cpu in range(cpus)]))
        if guarded:
            roles[-1]['reservations'] = reservations
    return dict(method=method, scope='calibration software intervals only', timing_acceptance=False,
                cores=len(cores), packages=len(packages), paired_cpus=sum(len(g) == 2 for g in cores.values())*2,
                roles=roles)
