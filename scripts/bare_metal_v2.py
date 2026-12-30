"""Strict offline reader for one TX-only boot. Historical parsing stays separate."""
import hashlib
import json
import os
import re
import subprocess
import zlib
from collections import Counter, defaultdict
from pathlib import Path
from unittest.mock import patch

import clocksource_evidence
import cpu_topology_evidence
import lock_validator_evidence
import per_cpu_evidence
import rcu_guests
import tsc_evidence
from memory_evidence import require

V1 = per_cpu_evidence.module('verify-bare-metal')
ALLOCATOR = per_cpu_evidence.module('per-cpu-allocator-guests')
BASELINE = per_cpu_evidence.module('verify-concurrency-baseline')
CONTRACTS = dict(TSC_CLOCKSOURCE_CONTRACT='native-tsc-timekeeping',
                 TASK_STATE_CONTRACT='task-state-serialization',
                 SCHEDULER_REGISTRY_ACCOUNTING_CONTRACT='task-registry-accounting',
                 PER_CPU_RUNQUEUE_CONTRACT='cpu-owned-runqueues')
N = 24
WORKLOADS = ('wake-churn', 'cpu-batch', 'mixed-priority')
OPS = ('irq check', 'irq boot', 'mem', 'cpu topology', 'clockdiag check',
       'accounttest clock-smp 24 1000000', 'locktest progress 24 2000', 'cpulocal check',
       'alloctest hardening', 'alloctest cache', 'alloctest census', 'taskdiag rcu',
       'lockdiag stats', 'concurrency wake-churn', 'lockdiag stats', 'concurrency cpu-batch',
       'lockdiag stats', 'concurrency mixed-priority', 'lockdiag stats', 'clockdiag check',
       'taskdiag rcu', 'taskdiag check', 'irq check', 'mem')


def unique(pattern, data):
    matches = list(pattern.finditer(data) if isinstance(pattern, re.Pattern) else re.finditer(pattern, data, re.M))
    require(len(matches) == 1, f'expected one {pattern!s}, found {len(matches)}')
    return matches[0]


def ordered(text, markers):
    offset = 0
    for marker in markers:
        require(text.count(marker) == 1 and text.find(marker, offset) >= 0,
                'missing, repeated or out of order ' + marker)
        offset = text.index(marker) + len(marker)


def numeric(pattern, text):
    m = unique(pattern, text)
    require(m['status'] == 'PASS', 'unsuccessful command')
    return {k: int(v) if v.isdigit() else v for k, v in m.groupdict().items()}


def operations(raw):
    """Check original octets including CRLF before passing any body to a reader."""
    h = unique(rb'^\[MEASURE\]\[PLAN\] schema=2 run=([1-9]\d*) task=([1-9]\d*) '
               rb'life=([1-9]\d*) cpus=24 operations=24\r\n', raw)
    run = h[1]
    require(raw.count(b'[MEASURE]') == 2 + 2 * len(OPS), 'unexpected plan markers')
    require(h.start() > raw.index(b'[KERNEL] Entering Main Loop.'), 'early measurement')
    pos, last = h.end(), int(run)
    receipt = dict(run=last, task=int(h[2]), life=int(h[3]), operations=[])
    segments = defaultdict(list)
    for i, name in enumerate(OPS, 1):
        identity = b'run=%s seq=%d ' % (run, i)
        header = b'\r\n[MEASURE][OP] ' + identity + b'command=' + name.encode() + b'\r\n'
        require(raw.startswith(header, pos), f'operation {i} missing or out of order')
        start = pos + len(header)
        end = raw.index(b'\r\n[MEASURE][END] ', start)
        footer = re.compile(rb'\r\n\[MEASURE\]\[END\] ' + identity +
                            rb'rc=0 same=1 begin_ns=(\d+) end_ns=(\d+) bytes=(\d+) '
                            rb'crc=([0-9a-f]{8})\r\n').match(raw, end)
        require(footer is not None, f'operation {i} completion')
        a, b, length = map(int, footer.groups()[:3])
        body = raw[start:end]
        require(0 < length == len(body) and zlib.crc32(body) == int(footer[4], 16),
                f'operation {i} bytes/CRC')
        require(last <= a <= b < 2**64, f'operation {i} time')
        pos, last = footer.end(), b
        receipt['operations'].append(dict(seq=i, command=name, begin_ns=a, end_ns=b,
                                          bytes=length, crc=footer[4].decode()))
        segments[name].append(body.decode('ascii').replace('\r\n', '\n'))
    require(raw.startswith(b'\r\n[MEASURE][RESULT] PASS run=%s completed=24\r\n' % run, pos),
            'no final completion')
    return receipt, segments


def clock(lines, apics, bsp, physical):
    tsc_evidence.calibration_revision(lines, 2)
    header = lock_validator_evidence.records(lines, '[CLOCKSOURCE]')
    require(len(header) == 1 and header[0]['bsp'] == bsp, 'clock selection')
    source = header[0]['source']
    if source == 4:
        native = tsc_evidence.boot(lines, N, 4)
        result = dict(source=4, epoch=4, native=native,
                      cpus=[dict(preparation=r) for r in native['cpus']])
    else:
        # The v3 grammar owns only these lines. Replay the revision-2 TSC
        # rejection separately, without using the historical source manifest.
        result = clocksource_evidence.boot('\n'.join(line for line in lines
                                                     if line.startswith('[CLOCKSOURCE')), N)
        native = tsc_evidence.native_decision(lines, N, source, bsp)
        result['native'] = native
    require(sorted((r['cpu'], r['apic']) for r in native['cpus']) == list(enumerate(apics)),
            'clock calibration APIC mismatch')
    require(not physical or source == 4, 'physical clock lacks qualified TSC')
    return result


def boot(text, profile, source_id, physical):
    require(re.fullmatch('[0-9a-f]{16}', source_id or ''), 'missing source ID')
    require(text.count('[BOOT][IMAGE]') == 1 and '@H2 ' not in text and
            '[SERIAL] ready io=' not in text and '[SERIAL_PROOF]' not in text, 'mixed profiles')
    # The BSP brackets PCI worker lifetime. The worker has its own pair
    # of progress records with a source and a terminal disposition.
    pci = re.findall(r'\[BOOT\]\[PROGRESS\] stage=PCI_(?:BEGIN|SCAN_COMPLETE) '
                     r'monotonic_ms=\d+ clockevent_ticks=\d+[^\n]*\n', text)
    require(len(pci) == 4 and [r.split('stage=')[1].split()[0] for r in pci] ==
            ['PCI_BEGIN', 'PCI_BEGIN', 'PCI_SCAN_COMPLETE', 'PCI_SCAN_COMPLETE']
            and pci[1].endswith(' source=MCFG\n') and pci[2].endswith(' status=COMPLETE\n')
            and all(re.search(r'clockevent_ticks=\d+\n$', pci[i]) for i in (0,3)), 'PCI boundaries')
    ordered(text, ['HobbyOS Started (UEFI Bootloader)',
                   f'[BOOT][IMAGE] schema=2 profile={profile} source={source_id} rx=0\n',
                   '[GRAPHICS][EARLY_CLEAR] PASS', '[GRAPHICS][LOADING] BEGIN',
                   '[GRAPHICS][SPLASH_SELFTEST] PASS tests=8', 'stage=CPU_RELEASE ',
                   pci[0], pci[1], '=== xHCI DRIVER INITIALIZATION ===',
                   '[XHCI] Starting Controller... OK (Running).', '[XHCI] Ports detected: USB2=',
                   pci[2], pci[3], 'stage=CORE_COMPLETE ',
                   '[GRAPHICS][LOADING] END', '[GRAPHICS][SPLASH] BEGIN',
                   '[GRAPHICS][SPLASH] FADE_IN progress=100', '[GRAPHICS][SPLASH] HOLD',
                   '[GRAPHICS][SPLASH] FADE_OUT progress=0',
                   '[GRAPHICS][SPLASH] COMPLETE result=COMPLETE console_suspended=0',
                   'stage=TERMINAL_TRANSITION ', '[BOOT][SHELL_READY] PASS',
                   '[BOOT][RUNTIME_READY] PASS cpus=24/24 scheduler=1 dpc=1 shell=1 input=1 modal=1 pci=1 ',
                   '[BOOT][TEST_READY] PASS autorun=0 selftests=0', '[KERNEL] Entering Main Loop.'])
    for marker in ('[SCHED][BOOT] START_OK online=24 discovered=24 failed=0',
                   '[SMP][CAPACITY] detected=24 admitted=24 excluded=0 unreachable=0 limit=2048',
                   '[IRQ][CPU_READY_SUMMARY] expected=24 ready=24 failed=0 waiting=0 deadline_us=10000000 abort=0',
                   '[IRQ][PIC] QUIESCENT', '[IRQ][IOAPIC] QUIESCENT',
                   '[IRQ][BOOTSTRAP] CPUS_PREPARED cpus=24', '[IRQ][BSP_LAPIC_PROBE] PASS',
                   '[CLOCK][HPET_CLOCKSOURCE_PROBE] PASS', '[CLOCK][HPET_TIMER0] QUIESCENT irq_enabled=0 route_enabled=0 pending=0 legacy=0',
                   '[IRQ][BOOTSTRAP] CLOCKEVENT_ACTIVE cpus=24', '[USB] Hotplug State Machine Initialized.'):
        require(text.count(marker) == 1, 'boot marker ' + marker)
    online = re.findall(r'\[SMP\]\[CPU\] ONLINE slot=(\d+) apic=(\d+) role=(BSP|AP)', text)
    pairs = sorted((int(i), int(a)) for i, a, _ in online)
    apics = [a for _, a in pairs]
    require([s for s, _ in pairs] == list(range(N)) and len(set(apics)) == N, 'online CPU set')
    bsp, = (int(s) for s, a, role in online if role == 'BSP')
    unique(rf'\[CLOCKEVENT\]\[RUNTIME\] ACTIVE source=BSP_LAPIC bsp_slot={bsp} period_us=1000$', text)
    ready = re.findall(r'\[IRQ\]\[CPU_READY\] PASS slot=(\d+) apic=(\d+) timer_us=1000 handoff=1 preempt=1 stage=READY', text)
    require(pairs == sorted((int(i), int(a)) for i, a in ready), 'IRQ identity')
    total, span, bitmap = map(int, unique(r'\[PMM\]\[CAPACITY\] ram_bytes=(\d+) span_bytes=(\d+) bitmap_bytes=(\d+)', text).groups())
    mapping = unique(r'\[RAM_MAP\] PRELOAD verified=1 root=([\da-fA-F]+) tables=\d+ ram_bytes=(\d+) leaves_4k=(\d+) leaves_2m=(\d+) leaves_1g=(\d+) nx=1', text)
    n, small, medium, large = map(int, mapping.groups()[1:])
    require(total == n == small*4096 + medium*2**21 + large*2**30 and 4*2**30 < total <= span,
            'RAM leaf coverage')
    active = unique(r'\[RAM_MAP\] ACTIVE root=([\da-fA-F]+) base=[\da-fA-F]+ span=[\da-fA-F]+ ceiling=([\da-fA-F]+) epoch=\d+ bitmap_rebased=1 identity_retained=0 nx=ENABLED', text)
    require(mapping[1] == active[1] and int(active[2], 16) == span and not span % 4096 and
            bitmap == ((span//4096 + 7)//8*2 + 4095)//4096*4096, 'active map/PMM')
    loading = unique(r'\[GRAPHICS\]\[LOADING\] END frames=(\d+) release_ms=(\d+) early_gap_ms=(\d+) runtime_gap_ms=(\d+)', text)
    release = unique(r'stage=CPU_RELEASE monotonic_ms=(\d+) clockevent_ticks=0$', text)
    require(int(loading[1]) > 1 and loading[2] == release[1], 'spinner or release origin')
    topology = {int(s): (int(a), role) for s, a, role in online}
    _, bases = per_cpu_evidence.boot_binding(text, topology, int(active[1], 16))
    return dict(apics=apics, bsp=bsp, ram_bytes=total, span_bytes=span, bitmap_bytes=bitmap,
                bases=bases,
                loading=dict(zip(('frames','release_ms','early_gap_ms','runtime_gap_ms'),map(int,loading.groups()))),
                clock=clock(text.splitlines(), apics, bsp, physical))


def memory(text, facts):
    m = numeric(V1.MEMORY_RE, text)
    require(m['pmm_free'] + m['pmm_used'] == m['pmm_total'] == facts['ram_bytes'] and
            m['heap_used'] + m['heap_free'] == m['heap_total'] > 0 and
            m['heap_free_blocks'] <= m['heap_blocks'] and m['heap_largest_free'] <= m['heap_free'] and
            m['pmm_integrity'] == m['heap_integrity'] == 1, 'memory consistency')
    return m


def processor(text, facts, physical, full):
    cpu = numeric(V1.CPU_RE, text)
    require(cpu['logical_cpus'] == N and cpu['long_mode'] == 1 and cpu['max_basic'] > 0, 'CPUID')
    if physical:
        require(cpu['vendor'] == 'GenuineIntel' and cpu['family'] == 6 and cpu['model'] == 151 and
                cpu['hybrid'] == 1 and cpu['core_type'] in (32,64), 'i9 identity')
    rows = cpu_topology_evidence.records(text)
    if full:
        proof = cpu_topology_evidence.verify(text, N, geometry=None if physical else (1,24,1))
    else:
        require(set(rows) == {'CPU', 'SUMMARY'}, 'production raw CPUID')
        proof = dict(summary=rows['SUMMARY'][0], raw_queries=0, issued_queries=0)
    cpus = sorted(rows['CPU'], key=lambda r:r['slot'])
    require([r['slot'] for r in cpus] == list(range(N)) and
            [r['apic'] for r in cpus] == facts['apics'] and
            [r['slot'] for r in cpus if r['bsp']] == [facts['bsp']], 'CPUID/APIC mismatch')
    summary = proof['summary']
    require(summary['source'] and not summary['reason'] and not summary['cache_status']
            and not summary['cache_reason'], 'topology fallback')
    cores = defaultdict(list)
    for row in cpus:
        require(row['generation'] == summary['generation'] and row['source'] == summary['source']
                and not row['reason'] and not row['cache_status'] and not row['cache_reason'],
                'inconsistent CPU topology')
        cores[row['package_key'],row['core_key']].append(row)
    groups = Counter()
    for members in cores.values():
        types = {m['core_type'] for m in members}
        require(len(types) == 1 and len({m['thread_id'] for m in members}) == len(members),
                'sibling geometry')
        groups[next(iter(types)), len(members)] += 1
    require(len(cores) == summary['cores'] and summary['cpus'] == N, 'topology count')
    if physical:
        require(groups == {(64,2):8,(32,1):8} and summary['packages'] == 1 and
                summary['hybrid_cpus'] == summary['known_core_types'] == 24, 'i9 geometry')
    return dict(cpu=cpu, summary=summary, raw=proof['raw_queries'], queried=proof['issued_queries'],
                groups=[dict(core_type=k[0], threads=k[1], cores=v) for k,v in groups.items()])


def irq(text):
    r = numeric(V1.IRQ_CHECK_RE, text)
    require(r['clocksource'] == 'HPET' and r['clockevent'] == 'BSP_LAPIC' and
            r['period'] == 1000 and r['hpet'] == 'QUIESCENT' and r['reason'] == 'ok' and
            not any(r[k] for k in ('non_bsp','stray','unexpected','imbalance')) and
            r['ready'] == r['expected'] == N and min(r['controllers'],r['routes']) > 0,
            'IRQ availability/clockevent')
    return r


def irq_boot(text, facts):
    r = numeric(V1.IRQ_BOOT_RE, text)
    require(r['snapshots'] == N <= r['polls'] and
            r['acquisition'] + r['publication'] == r['elapsed'] <= r['budget'] == 5000,
            'IRQ boot budget')
    unique(r'^\[IRQ\]\[BOOT\] state=SERVICES_ACTIVE cpus_prepared=24 cpus_verified=24 '
           r'runtime_ready=24/24 handoffs=24 preemption=24 failed=0$', text)
    rows = lock_validator_evidence.records(text.splitlines(), '[IRQ][BOOT_CPU]')
    require(len(rows) == N, 'IRQ per-CPU coverage')
    for i,r in enumerate(rows):
        require(r['slot'] == i and r['apic'] == facts['apics'][i] and
                r['entered'] == r['returned'] > 0 and r['depth'] == r['unexpected'] == 0 and
                r['handoff'] == r['preempt'] == r['ready'] == 1, 'IRQ CPU state')
    return rows


def lock_progress(text):
    r = numeric(V1.LOCK_RE, text)
    require(r['acquisitions'] == r['samples'] == 48000 and r['iterations'] == 2000 and
            r['cpus'] == r['slots'] == r['reaped'] == r['max_active'] == N and
            r['slot_mask'] == (1 << N)-1 and r['distance'] <= r['limit'] == N-1 and
            r['exclusive'] == r['if_violations'] == 0 and 0 < r['contended'] <= 48000 and
            r['trylock'] == r['static_zero'] == 1, 'lock progress')
    workers = lock_validator_evidence.records(text.splitlines(), '[LOCKTEST][WORKER]')
    cpu = lock_validator_evidence.records(text.splitlines(), '[LOCKTEST][CPU]')
    require([(w['index'],w['acquisitions']) for w in workers] == [(i,2000) for i in range(N)]
            and [c['slot'] for c in cpu] == list(range(N))
            and all(c['acquisitions'] > 0 for c in cpu)
            and sum(c['acquisitions'] for c in cpu) == 48000, 'lock progress populations')
    return dict(result=r, cpus=cpu)


def diagnostics(segments, facts):
    def one(name):
        body, = segments[name]
        return body

    topology = {i:(a,) for i,a in enumerate(facts['apics'])}
    local = per_cpu_evidence.segment_proof(one('cpulocal check').splitlines(),
                                           'cpulocal check', topology, facts['bases'])
    checks = [tsc_evidence.runtime(b.splitlines(),facts['clock']) for b in segments['clockdiag check']]
    smp = unique(r'^\[ACCOUNT\]\[CLOCK_SMP\] PASS reads=1000000 migrations=(\d+) '
                 r'api_regressions=0 local_regressions=0 cross_lag=(\d+) worker_handles_gone=24 '
                 r'global_reaped_delta=(\d+) active_reaped=(\d+) active_reap_calls=(\d+) free_inflight=0$',
                 one('accounttest clock-smp 24 1000000'))
    hard = numeric(V1.ALLOC_RE, one('alloctest hardening'))
    require(all(v == (2 if k in ('heap_overflow','heap_double') else 3 if k == 'bitmap_words' else 1)
                for k,v in hard.items() if k not in ('status','pmm_word_calls','pmm_word_iterations'))
            and hard['pmm_word_iterations'] >= hard['pmm_word_calls'] > 0, 'allocator hardening')
    cache = ALLOCATOR.decode(one('alloctest cache').splitlines())
    ALLOCATOR.validate(cache, N, topology)
    census, = ALLOCATOR.decode(one('alloctest census').splitlines())
    ALLOCATOR.census(census)
    rcu = []
    for b in segments['taskdiag rcu']:
        rows = rcu_guests.decode(b.splitlines())
        rcu_guests.validate('taskdiag rcu',rows,topology)
        rcu.append(rows[0])
    state, = lock_validator_evidence.records(one('taskdiag check').splitlines(), '[TASKDIAG][CHECK] PASS')
    require(state['trace_valid'] == 1 and not any(state[k] for k in (
            'registry','scheduler','modal','modal_ui','input','free_inflight','structural_faults',
            'timer_underflows','runtime_overflows','clock_corruption','refs_balance','format_failures','parser_failures')),
            'task diagnostics')
    return dict(cpu_local=local, clock_checks=checks, clock_smp=smp[0], hardening=hard,
                cache=cache[-1], census=census, rcu=rcu, tasks=state,
                locks=lock_progress(one('locktest progress 24 2000')),
                irq=[irq(b) for b in segments['irq check']], irq_boot=irq_boot(one('irq boot'),facts))


def reconcile_class(first, last, row, *, task_state_bound=0):
    """Reconcile two inner graph cuts against the enclosing lockdiag cuts.

    The after-acquisition stamp precedes graph admission. A CPU can own a
    physical lock, with both stamps valid, while still pending in the graph.
    Release sampling, in contrast, takes place inside the graph gate.
    """
    def delta(field):
        return last[field] - first[field]
    outside = delta('acquired') - row['acquired']
    late = delta('wait_valid') - row['waits']
    ns = delta('wait_total') - row['wait_ns']
    require(0 <= late <= outside and
            0 <= delta('contended') - row['contended'] <= outside and
            delta('wait_unavailable') - row['wait_unavailable'] == outside - late >= 0 and
            delta('hold_unavailable') - row['hold_unavailable'] ==
            delta('released') - row['released'] >= 0, 'outside window population')
    require(delta('wait_invalid') == row['wait_invalid'] and
            delta('hold_invalid') == row['hold_invalid'] and
            delta('hold_valid') == row['holds'], 'duration count vs lifetime')
    require(last['hold_max'] == max(first['hold_max'], row['hold_peak_ns']),
            'hold peak vs lifetime')
    peak = max(first['wait_max'], row['wait_peak_ns'])
    require(0 <= ns <= late * last['wait_max'] and peak <= last['wait_max'] and
            (peak == last['wait_max'] or ns >= last['wait_max']), 'wait sum or maximum')
    if late:
        # These IF-clear classes have a known inventory. Each unpublished
        # acquisition requires a distinct physical instance and publisher.
        limit = {'scheduler': 1, 'cpu-runqueue': N}.get(last['name'], 0)
        require(task_state_bound in (0, N*32), 'task-state bound policy')
        if task_state_bound and last['name'] == 'task-state':
            require(first['id'] == last['id'] == row['id'] == 40,
                    'task-state class identity')
            limit = task_state_bound
        require(late + max(0, row['acquired'] - row['released']) <= limit,
                'pending acquisitions exceed available instances')
        return dict(id=row['id'], name=last['name'], samples=late, wait_ns=ns)


def window(lines, generation, source, before, after, workers, *, required_class='cpu-runqueue',
           task_state_bound=0):
    records = lock_validator_evidence.records
    timing, = records(lines, '[WINDOW][TIMING]')
    require(timing == dict(collection=2*generation, source=source, divisor=64 if source==1 else 1,
                           unit='ns', validation='continuous'), 'wrong timing policy')
    a, b = before['snapshot'], after['snapshot']
    # One initial and one final inner snapshot between consecutive lockdiags.
    require(a['collection'] == 2*generation-1 and b['collection'] == 2*generation+1 and
            a['timing'] == b['timing'] == 'disabled' and b['sequence'] == a['sequence'] + 3,
            'timing window boundaries')
    first = {r['id']:r for r in before['classes']}
    last = {r['id']:r for r in after['classes']}
    classes = records(lines, '[WINDOW][LOCK]')
    require([r['id'] for r in classes] == sorted(first), 'missing lock classes')
    outside_waits = []
    for r in classes:
        i = r['id']
        require(set(r) == set('collection id acquired released contended wait_ns wait_peak_ns '
                              'waits wait_invalid wait_unavailable hold_ns hold_peak_ns holds '
                              'hold_invalid hold_unavailable'.split()) and
                all(isinstance(x,int) and 0 <= x < 2**64 for x in r.values()) and
                r['collection'] == 2*generation and r['contended'] <= r['acquired'],
                'window fields')
        for field in ('acquired','released','contended'):
            require(r[field] <= last[i][field] - first[i][field], 'class counts outside snapshot')
        for kind,count in (('wait','acquired'),('hold','released')):
            samples = r[kind+'s']
            total, peak = r[kind+'_ns'], r[kind+'_peak_ns']
            require(samples + r[kind+'_invalid'] + r[kind+'_unavailable'] == r[count] and
                    peak <= total <= samples*peak and peak <= last[i][kind+'_max'],
                    'duration sample accounting')
        extra = reconcile_class(first[i], last[i], r, task_state_bound=task_state_bound)
        if extra:
            outside_waits.append(extra)
        r['name'] = last[i]['name']
    require(sum(x['samples'] for x in outside_waits) < N, 'pending acquisition CPU count')
    require(required_class in ('scheduler', 'cpu-runqueue'), 'window required class')
    queue, = [r for r in classes if r['name'] == required_class]
    require(min(queue[k] for k in ('waits','holds','wait_ns','hold_ns')) > 0, 'unmeasured queues')
    batch = records(lines, '[WINDOW][BATCH]')
    require(sum(x.count('[WINDOW]') for x in lines) == len(classes)+len(batch)+1,
            'unknown window record')
    slots = defaultdict(dict)
    for r in batch:
        index, slot = r['index'],r['slot']
        require(set(r) == {'index','slot','batches'} and 0 <= slot < N and
                0 <= index < len(workers) and slot not in slots[index] and r['batches'] > 0,
                'batch identities')
        slots[index][slot] = r['batches']
    for w in workers:
        cells = slots[w['index']]
        require(sum(cells.values()) == w['batches'] and sum(1 << s for s in cells) == w['slots'],
                'batch distribution')
    result = dict(timing=timing, classes=classes,
                  batch_endpoints=[sum(s.get(i,0) for s in slots.values()) for i in range(N)])
    if outside_waits:
        result['outside_waits'] = outside_waits
    return result


def workloads(segments, facts, receipt):
    snapshots = [lock_validator_evidence.statistics(s.splitlines()) for s in segments['lockdiag stats']]
    result = []
    for i, name in enumerate(WORKLOADS):
        command = 'concurrency '+name
        lines = segments[command][0].splitlines()
        outcome = BASELINE.reduce_workload(lines, name, N, True, measurement_plan=True)
        s = outcome['session']
        op, = [r for r in receipt['operations'] if r['command'] == command]
        require(s['source'] == facts['clock']['source'] and s['generation'] == i+1 and
                op['begin_ns'] <= s['begin_ns'] < s['end_ns'] <= op['end_ns'],
                'session/clock mismatch')
        require(outcome['coverage_status'] == 'PASS', name+' inconclusive coverage')
        outcome['window'] = window(lines, i+1, s['source'], snapshots[i], snapshots[i+1],
                                   outcome['worker_rows'])
        result.append(outcome)
    return result


def verify(raw, profile, source_id, physical):
    require(profile in ('selftest','production'), 'profile')
    require(not re.search(rb'PANIC|#PF|#GP|TRIPLE[ _-]?FAULT|STRUCTURAL_FAULT|FINISH_FAULT|'
                          rb'\[UEFI\] ERROR|\[SMP\]\[CPU\] ERROR|\] FAIL(?: |\r|\n)|'
                          rb'\[CPU_REQUEST\]\[FAIL\]|\[ASSERT\]\[FATAL\]',raw), 'fault marker')
    text = raw.decode('ascii', errors='replace').replace('\r\n','\n')
    require(text.count('[KERNEL] Entering Main Loop.') == 1, 'boot count')
    prefix, suffix = text.split('[KERNEL] Entering Main Loop.')
    with patch.dict(os.environ, CONTRACTS):
        facts = boot(text, profile, source_id, physical)
        report = dict(schema=2, profile=profile, source_id=source_id, cpus=N, boot=facts,
                      environment='physical' if physical else 'qemu',
                      serial_sha256=hashlib.sha256(raw).hexdigest(), serial_bytes=len(raw))
        if profile == 'selftest':
            receipt, segments = operations(raw)
            require(text.count('[ASSERT][WARN]') == segments['alloctest hardening'][0].count('[ASSERT][WARN]') == 11,
                    'unexpected warning outside the 11 rejected allocator cases')
            report['plan'] = receipt
            report['memory'] = [memory(s,facts) for s in segments['mem']]
            report['cpu'] = processor(segments['cpu topology'][0],facts,physical,True)
            report['diagnostics'] = diagnostics(segments,facts)
            report['workloads'] = workloads(segments,facts,receipt)
        else:
            require(not any(tag in text for tag in ('[MEASURE]', '[LOCKTEST]', '[ALLOCTEST]',
                    '[IRQ][CHECK]', '[ASSERT][WARN]', '[LOCK_STAT]', '[WINDOW]', '[TASKDIAG]',
                    '[CONCURRENCY]', '[BUILD_PROFILE]', '[CPU_TOPOLOGY][RAW]')),
                    'lab data in production')
            ordered(suffix,['[MEM][SUMMARY] PASS','[CPU][SUMMARY] PASS','[CPU_TOPOLOGY][SUMMARY]'])
            require(raw.endswith(b'\r\n'), 'unterminated production log')
            report['memory'] = [memory(suffix,facts)]
            report['cpu'] = processor(suffix,facts,physical,False)
        ready = unique(r'\[CPU_TOPOLOGY\]\[READY\] schema=1 generation=(\d+) source=(\d+) cpus=(\d+) '
                       r'cores=(\d+) packages=(\d+) reason=(\d+) cache_status=(\d+) cache_reason=(\d+)',prefix)
        summary = report['cpu']['summary']
        require([summary[k] for k in ('generation','source','cpus','cores','packages','reason',
                                      'cache_status','cache_reason')] == list(map(int,ready.groups())),
                'boot vs command topology')
        require(text.count('[MEM][SUMMARY]') == len(report['memory']) and text.count('[CPU][SUMMARY]') == 1,
                'query mixing')
        return dict(status='PASS', **report)


def candidate(directory, source_id):
    root = directory.resolve(strict=True)
    require(re.fullmatch('[0-9a-f]{16}',source_id or ''), 'missing source ID')
    manifest = V1.read_manifest(root/'SHA256SUMS')
    require('candidate.json' in manifest, 'candidate manifest')
    for name, digest in manifest.items():
        path = root / name
        require(not Path(name).is_absolute() and '..' not in Path(name).parts and
                path.resolve() == path and path.is_file() and V1.sha256(path) == digest,
                'candidate hash/path '+name)
    meta = json.loads((root/'candidate.json').read_text())
    require(meta['schema'] == 2 and meta['source_id'] == source_id and
            re.fullmatch('[0-9a-f]{40}',meta['commit']) and re.fullmatch('[0-9a-f]{40}',meta['tree']),
            'source identity')
    profiles = meta['profiles']
    require(set(profiles) == {'production','selftest'}, 'profile set')
    for role, facts in profiles.items():
        folder = root/role
        lab = int(role=='selftest')
        expected = dict(MAX_CPUS=2048, SELFTEST=lab, DEBUG_ASSERT=lab, LOCK_VALIDATOR=lab,
                        SELFTEST_AUTORUN=0, SERIAL_CONSOLE=0, SERIAL_PROOF_DIAGNOSTIC=0,
                        MEASUREMENT_PLAN=lab, CONCURRENCY_MEASURE=lab, IRQ_LATENCY=0,
                        CONCURRENCY_WAKE_BATCHES=1)
        require(facts['flags'] == expected and facts['target'] == ('image' if lab else 'production-image'),
                'candidate flags')
        require(set(facts['files']) == {'kernel.elf','BOOTX64.EFI','hobbyos.img'}, 'build files')
        for name, item in facts['files'].items():
            path = folder/name
            require(item['size'] == path.stat().st_size > 0 and
                    item['sha256'] == manifest[f'{role}/{name}'], 'build identity')
        require(f'{role}/payload-manifest.txt' in manifest, 'payload list')
        V1.verify_payload_manifest(folder)
        elf = folder/'kernel.elf'
        raw = elf.read_bytes()
        marker = f'[BOOT][IMAGE] schema=2 profile={role} source={source_id} rx=0\n'.encode()
        require(raw.count(b'[BOOT][IMAGE]') == raw.count(marker) == 1, 'build marker')
        symbols = {s.split()[-1] for s in subprocess.check_output(['nm',str(elf)],text=True).splitlines() if s.strip()}
        require({'cmd_cpu','cmd_mem'} <= symbols and not any(s.startswith(('serial_console_','serial_proof_'))
                                                          for s in symbols), 'RX/proof role')
        for symbol in ('measurement_plan_run','serial_measurement_begin','cmd_concurrency',
                       'cmd_taskdiag','cmd_irq','cmd_lockdiag','cmd_locktest','cmd_alloctest'):
            require((symbol in symbols) == bool(lab), 'incorrect role for '+symbol)
    artifacts = {role:V1.read_manifest(root/role/'payload-manifest.txt') for role in profiles}
    a,b = artifacts.values()
    require({key for key in a if a[key] != b[key]} == {'/kernel.elf'}, 'cross-profile payload mismatch')
    return dict(status='PASS',manifest_sha256=V1.sha256(root/'SHA256SUMS'), **meta)


def main(args):
    if args.command == 'log':
        require((args.cpus,args.iterations) == (N,2000), 'unexpected profile geometry')
        data = verify(args.serial.read_bytes(),args.profile,args.source_id,args.environment=='physical')
    else:
        data = candidate(args.directory,args.source_id)
    print(json.dumps(data, indent=2, allow_nan=False))
