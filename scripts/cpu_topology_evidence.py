"""Independent CPUID bitfield/set oracle for immutable topology serial exports.

No kernel decoder is imported or executed to compute expected relationships.
CPUID capacities partition APIC addresses; observed MADT slots supply members.
"""
import collections
import re
import memory_evidence as E

NO_INDEX = (1 << 32) - 1
FIELDS = {
    'SUMMARY': 'schema generation source cpus cores packages reason reason_slot cache_status cache_reason l2_domains llc_domains hybrid_cpus known_core_types',
    'CPU': 'schema generation slot apic acpi bsp source parser reason reason_leaf reason_subleaf smt_shift package_shift thread_id core_id core_key package_key levels caches cache_status cache_reason hybrid core_type core_type_known native_model l2_index llc_index',
    'DOMAIN': 'schema slot domain word bits',
    'RAW': 'schema slot index leaf subleaf queried eax ebx ecx edx',
    'LEVEL': 'schema slot index type shift advertised local_id',
    'CACHE': 'schema slot index type level capacity shift key line partitions ways sets bytes flags',
    'CACHE_MEMBERS': 'schema slot index word bits',
}
QUERY_IDS = [(x, 0) for x in (0, 1, 7, 26)] + [(x, n) for x in (31, 11) for n in range(8)] + [(4, n) for n in range(17)]


def records(text):
    groups = collections.defaultdict(list)
    for line in text.splitlines():
        if '[CPU_TOPOLOGY]' not in line:
            continue
        match = re.fullmatch(r'\[CPU_TOPOLOGY\]\[([A-Z_]+)\] (.+)', line)
        E.require(match is not None and match[1] in FIELDS, 'TOPOLOGY_RECORD_BOUNDARY')
        kind, values = match.groups()
        tokens = values.split()
        row = {}
        for token in tokens:
            key, separator, value = token.partition('=')
            E.require(separator and key not in row and re.fullmatch(r'(0|[1-9][0-9]*|0x[0-9a-f]+)', value),
                      'TOPOLOGY_RECORD_TOKEN')
            row[key] = int(value, 16 if value.startswith('0x') else 10)
            E.require(row[key] < (1 << 64), 'TOPOLOGY_RECORD_RANGE')
        E.require(set(row) == set(FIELDS[kind].split()) and row['schema'] == 1, 'TOPOLOGY_RECORD_SCHEMA')
        groups[kind].append(row)
    E.require(len(groups['SUMMARY']) == 1, 'TOPOLOGY_SUMMARY_COUNT')
    return groups


def keyed(rows, fields):
    index = {tuple(row[name] for name in fields): row for row in rows}
    E.require(len(index) == len(rows), 'TOPOLOGY_DUPLICATE_RECORD')
    return index


def regs(query):
    return tuple(query[k] for k in ('eax', 'ebx', 'ecx', 'edx'))


def interval(apic, width):
    size = 2 ** width
    first = (apic // size) * size
    return first, first + size


def members(apics, slot, width):
    low, high = interval(apics[slot], width)
    return frozenset(i for i, apic in enumerate(apics) if low <= apic < high)


def bitmap(slots):
    return sum(2 ** slot for slot in slots)


def local(raw, identity):
    """Reconstruct fields using architectural slices and bounded raw queries."""
    E.require(len(raw) == 37 and all((q['leaf'], q['subleaf']) == QUERY_IDS[n]
              and q['queried'] in (0, 1, 2) for n, q in enumerate(raw)), 'TOPOLOGY_RAW_QUERY_ID')
    E.require(all(all(0 <= r < 2**32 for r in regs(q)) for q in raw), 'TOPOLOGY_CPUID_RANGE')
    E.require(all(q['queried'] or not any(regs(q)) for q in raw), 'TOPOLOGY_UNQUERIED_BYTES')
    apic, slot = identity['apic'], identity['slot']
    maximum, vb, vc, vd = regs(raw[0])
    intel = (vb, vc, vd) == (0x756e6547, 0x6c65746e, 0x49656e69)
    expected_queries = {0}
    if raw[0]['queried'] == 1:
        expected_queries |= {n for n in (1, 2, 3) if QUERY_IDS[n][0] <= maximum}
        if intel:
            for first, leaf in ((4, 31), (12, 11)):
                if leaf > maximum:
                    continue
                if leaf == 11 and maximum >= 31:
                    a, b, c, _ = regs(raw[4])
                    if raw[4]['queried'] != 1 or a or b or c & ~255:
                        continue
                for n in range(first, first + 8):
                    expected_queries.add(n)
                    if raw[n]['queried'] != 1 or not raw[n]['ebx'] & 65535:
                        break
            if maximum >= 4:
                for n in range(20, 37):
                    expected_queries.add(n)
                    if raw[n]['queried'] != 1 or not raw[n]['eax'] & 31:
                        break
    E.require({n for n, q in enumerate(raw) if q['queried']} == expected_queries, 'TOPOLOGY_QUERY_COVERAGE')
    result = dict(schema=1, generation=1, **{k: identity[k] for k in ('slot', 'apic', 'acpi', 'bsp')},
        source=0, parser=0, reason=0, reason_leaf=0, reason_subleaf=0, smt_shift=0,
        package_shift=0, thread_id=0, core_id=slot, core_key=slot, package_key=0,
        levels=0, caches=0, cache_status=0, cache_reason=0, hybrid=0,
        core_type=0, core_type_known=0, native_model=0, l2_index=NO_INDEX, llc_index=NO_INDEX)
    levels, caches = [], []
    if raw[0]['queried'] != 1:
        result['reason'] = 3
    elif not intel:
        result['reason'] = 1
    else:
        result['hybrid'] = int(raw[2]['queried'] == 1 and bool(raw[2]['edx'] & 2**15))
        if raw[3]['queried'] == 1:
            a, b, c, d = regs(raw[3])
            result.update(core_type=a // 2**24, native_model=a % 2**24,
                          core_type_known=int(a // 2**24 in (32, 64) and not (b or c or d)))
        for leaf, first in ((31, 4), (11, 12)):
            q = raw[first]
            if (maximum < leaf and q['queried'] == 0) or (q['queried'] == 1 and not
                    (q['eax'] or q['ebx'] or q['ecx'] & ~255)):
                continue
            previous_width, previous_rank = 0, 0
            failure = None
            for index in range(8):
                q = raw[first + index]; a, b, c, d = regs(q)
                typ, width, count = (c // 256) % 256, a % 32, b % 65536
                if q['queried'] != 1:
                    failure = (3, index); break
                if not count or not typ:
                    if a or b or typ or c // 65536 or c % 256 not in (0, index) or not {1, 2} <= {v['type'] for v in levels}:
                        failure = (4, index)
                    break
                E.require(d == apic, 'TOPOLOGY_ARCHITECTURAL_APIC_CONTRADICTION')
                if a >= 32 or b >= 65536 or c >= 65536:
                    failure = (8, index); break
                order = {1: 1, 2: 2, 3: 3, 4: 4, 5: 5, 6: 6}.get(typ)
                if order is None or leaf == 11 and typ not in (1, 2):
                    failure = (5, index); break
                if c % 256 != index or order <= previous_rank or index == 0 and typ != 1 or typ > 2 and 2 not in {v['type'] for v in levels}:
                    failure = (6, index); break
                if width < previous_width or count > 2**width:
                    failure = (7, index); break
                levels.append(dict(schema=1, slot=slot, index=index, type=typ, shift=width,
                    advertised=count, local_id=(apic % 2**width) // 2**previous_width))
                previous_width, previous_rank = width, order
            else:
                failure = (4, 8)
            if failure:
                result.update(reason=failure[0], reason_leaf=leaf, reason_subleaf=failure[1])
            else:
                smt = next(v['shift'] for v in levels if v['type'] == 1)
                result.update(source=2 if leaf == 31 else 1, parser=leaf, smt_shift=smt,
                    package_shift=previous_width, thread_id=apic % 2**smt,
                    core_id=(apic % 2**previous_width) // 2**smt,
                    core_key=apic // 2**smt, package_key=apic // 2**previous_width)
            break
        else:
            result.update(reason=2, reason_leaf=11)
        highest = 0
        def cache_reason(reason):
            if not result['cache_reason']: result['cache_reason'] = reason
        for index, q in enumerate(raw[20:]):
            a, b, c, d = regs(q)
            typ, level = a % 32, a // 32 % 8
            if q['queried'] != 1:
                cache_reason(3 if q['queried'] else 2); break
            if not typ:
                if any((a, b, c, d)): cache_reason(4)
                elif not index: cache_reason(2)
                elif not highest: cache_reason(10)
                break
            if index == 16: cache_reason(4); break
            if typ > 3 or not level: cache_reason(10); break
            if a & 0x3c00 or d >= 8: cache_reason(8); break
            if any(v['level'] == level and v['type'] == typ for v in caches):
                cache_reason(12); break
            capacity = a // 2**14 % 4096 + 1
            width = (capacity - 1).bit_length()
            line, partitions, ways, sets = b % 4096 + 1, b // 4096 % 1024 + 1, b // 2**22 + 1, c + 1
            size = line * partitions * ways * sets
            if size >= 2**64: cache_reason(11); break
            cache = dict(schema=1, slot=slot, index=index, type=typ, level=level,
                capacity=capacity, shift=width, key=apic // 2**width,
                line=line, partitions=partitions, ways=ways, sets=sets,
                bytes=size, flags=(a // 256 % 4) | (d * 4))
            caches.append(cache)
            if result['source'] and width > result['package_shift']: cache_reason(13)
            if typ != 2:
                if level == 2:
                    if result['l2_index'] != NO_INDEX: cache_reason(12)
                    result['l2_index'] = index
                if level > highest:
                    highest = level; result['llc_index'] = index
                elif level == highest: cache_reason(12)
    result.update(levels=len(levels), caches=len(caches))
    if not result['source'] and not result['cache_reason']: result['cache_reason'] = 15
    result['cache_status'] = 2 if result['cache_reason'] else 0
    return result, levels, caches


def reconstruct(identities, raw):
    decoded = [local(raw[i], identity) for i, identity in enumerate(identities)]
    cpus = [v[0] for v in decoded]; apics = [c['apic'] for c in cpus]
    count = len(cpus); online = frozenset(range(count))
    E.require(len(set(apics)) == count and sum(c['bsp'] for c in cpus) == 1 and
              all(c['bsp'] in (0, 1) for c in cpus), 'TOPOLOGY_BASE_IDENTITIES')
    rejected = [c for c in cpus if not c['source']]
    reason = rejected[0]['reason'] if rejected else 0
    reason_slot = rejected[0]['slot'] if rejected else NO_INDEX
    domains = {(i, 0): members(apics, i, c['smt_shift']) for i, c in enumerate(cpus)}
    domains.update({(i, 3): members(apics, i, c['package_shift']) for i, c in enumerate(cpus)})
    if not reason:
        for i, a in enumerate(cpus):
            for j, b in enumerate(cpus):
                package = j in domains[i, 3]; smt = j in domains[i, 0]
                if package != (i in domains[j, 3]) or smt != (i in domains[j, 0]) or not domains[i, 0] <= domains[i, 3]:
                    reason = 15
                if package and (a['package_shift'] != b['package_shift'] or
                    [(v['type'], v['shift'] if v['type'] != 1 else None) for v in decoded[i][1]] !=
                    [(v['type'], v['shift'] if v['type'] != 1 else None) for v in decoded[j][1]]): reason = 15
                if smt and any(a[k] != b[k] for k in ('smt_shift','hybrid','core_type','native_model')): reason = 15
    cache_reason = next((c['cache_reason'] for c in cpus if c['cache_reason']), 0)
    if reason:
        cache_reason = cache_reason or 15
        for i, c in enumerate(cpus):
            domains[i, 0], domains[i, 3] = frozenset((i,)), online
            c.update(source=0, smt_shift=0, package_shift=0, thread_id=0, package_key=0,
                     core_id=i, core_key=i, reason=c['reason'] or 15)
    cache_sets = {}
    for i, (_, _, caches) in enumerate(decoded):
        for n, cache in enumerate(caches):
            group = members(apics, i, cache['shift']) & domains[i, 3]
            cache_sets[i, n] = group
            signature = lambda v: {k: value for k, value in v.items() if k not in ('slot', 'index')}
            if not group or len(group) > cache['capacity'] or any(not any(signature(other) == signature(cache)
                    for other in decoded[j][2]) for j in group):
                cache_reason = cache_reason or 14
        for domain, field in ((1, 'l2_index'), (2, 'llc_index')):
            domains[i, domain] = cache_sets.get((i, cpus[i][field]), frozenset())
        if not domains[i, 1] <= domains[i, 2]: cache_reason = cache_reason or 14
    for i in range(count):
        for domain in (1, 2):
            if any(domains[i, domain] != domains[j, domain] for j in domains[i, domain]):
                cache_reason = cache_reason or 14
    if cache_reason:
        for i, c in enumerate(cpus):
            c.update(cache_status=2, cache_reason=c['cache_reason'] or cache_reason)
            domains[i, 1] = domains[i, 2] = frozenset()
        cache_sets = {key: frozenset() for key in cache_sets}
    sources = {c['source'] for c in cpus}
    summary = dict(schema=1, generation=1, source=next(iter(sources)) if len(sources) == 1 else 3,
        cpus=count, reason=reason, reason_slot=reason_slot, cache_status=2 if cache_reason else 0,
        cache_reason=cache_reason, hybrid_cpus=sum(c['hybrid'] for c in cpus),
        known_core_types=sum(c['core_type_known'] for c in cpus))
    for domain, field in ((0,'cores'), (1,'l2_domains'), (2,'llc_domains'), (3,'packages')):
        summary[field] = len({domains[i, domain] for i in range(count)} - {frozenset()})
    return summary, decoded, domains, cache_sets


def verify(text, count, identities=None, geometry=None, *, capacity=32):
    # Historical exports retain the 32-slot contract. Current callers select
    # the compiled capacity explicitly and must supply every reported word.
    E.require(capacity in (32,2048),'TOPOLOGY_CAPACITY_CONTRACT')
    groups = records(text)
    observed = keyed(groups['CPU'], ('slot',))
    E.require(set(observed) == {(i,) for i in range(count)} and 1 <= count <= capacity, 'TOPOLOGY_CPU_COVERAGE')
    if identities is None:
        identities = [{k: observed[i,][k] for k in ('slot','apic','acpi','bsp')} for i in range(count)]
    E.require(len(identities) == count and all(v['slot'] == i for i, v in enumerate(identities)), 'TOPOLOGY_IDENTITY_ORDER')
    for identity in identities:
        E.require(all(observed[identity['slot'],][k] == value for k, value in identity.items()), 'TOPOLOGY_MADT_BINDING')
    queries = keyed(groups['RAW'], ('slot', 'index'))
    E.require(set(queries) == {(i, n) for i in range(count) for n in range(37)}, 'TOPOLOGY_RAW_COVERAGE')
    summary, decoded, domains, cache_sets = reconstruct(identities, [[queries[i, n] for n in range(37)] for i in range(count)])
    E.require(groups['SUMMARY'][0] == summary, 'TOPOLOGY_RECOMPUTED_SUMMARY')
    E.require([observed[i,] for i in range(count)] == [v[0] for v in decoded], 'TOPOLOGY_RECOMPUTED_CPUS')
    E.require(keyed(groups['LEVEL'], ('slot','index')) == keyed([v for cpu in decoded for v in cpu[1]], ('slot','index')), 'TOPOLOGY_RECOMPUTED_LEVELS')
    E.require(keyed(groups['CACHE'], ('slot','index')) == keyed([v for cpu in decoded for v in cpu[2]], ('slot','index')), 'TOPOLOGY_RECOMPUTED_CACHES')
    words=(count+63)//64
    expected_domains = {(i,d,w): dict(schema=1,slot=i,domain=d,word=w,
        bits=(bitmap(slots)>>(64*w))&((1<<64)-1))
        for (i,d),slots in domains.items() for w in range(words)}
    E.require(keyed(groups['DOMAIN'], ('slot','domain','word')) == expected_domains, 'TOPOLOGY_RECOMPUTED_DOMAINS')
    expected_members = {(i,n,w): dict(schema=1,slot=i,index=n,word=w,
        bits=(bitmap(slots)>>(64*w))&((1<<64)-1))
        for (i,n),slots in cache_sets.items() for w in range(words)}
    E.require(keyed(groups['CACHE_MEMBERS'], ('slot','index','word')) == expected_members, 'TOPOLOGY_RECOMPUTED_CACHE_MEMBERS')
    if geometry:
        sockets, cores, threads = geometry
        E.require(count == sockets * cores * threads, 'TOPOLOGY_DECLARED_POPULATION')
        if summary['source']:
            E.require(summary['cores'] == sockets * cores and summary['packages'] == sockets and
                      all(len(domains[i,0]) == threads and len(domains[i,3]) == cores*threads for i in range(count)),
                      'TOPOLOGY_DECLARED_GEOMETRY')
    return {'status':'PASS_RECONSTRUCTED_CPUID', 'summary':summary,
            'raw_queries':count*37, 'issued_queries':sum(q['queried'] != 0 for q in queries.values()),
            'apic_ids':[c['apic'] for c in identities], 'parsers':sorted({c[0]['parser'] for c in decoded}),
            'authority':'Guest-exposed CPUID and declared VM geometry; not host or physical topology.'}
