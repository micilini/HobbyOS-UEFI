#!/usr/bin/env python3
"""Compiled-layout and causal command controls; these are not guest boots."""
import argparse
import copy
import json
from pathlib import Path
import re
import tempfile
import memory_evidence as E
import per_cpu_evidence as V
import cpu_topology_readback
import task_state_codegen
import task_state_readback


def run(elf=None):
    reader = V.module('assert-qemu')
    verifier = V.module('verify-assert-list-evidence')
    facts = task_state_codegen.layout(False)
    topology = cpu_topology_readback.layout()
    assert topology['maximum_cpus'] == facts['maximum_cpus'] == 2048
    assert topology['madt']['apic_id'] == [4, 4]
    assert topology['madt']['size'] == reader.TOPOLOGY_CPU_BYTES
    symbols = {
        'g_assertion_test_state': dict(address=0x100000),
        'g_assertion_test_fixture': dict(address=0x200000, size=96),
        'g_scheduler_cpus': dict(address=0x300000, size=facts['cpu']['size'] * facts['maximum_cpus']),
        'g_cpus': dict(address=0x400000, size=cpu_topology_readback.sizes(topology)['g_cpus']),
    }
    expected = dict(schema=1, layout=facts, elf_sha256='synthetic-command-control',
                    build_input_sha256=E.identity(E.manifest()),
                    producer_sha256=E.sha(E.ROOT / 'scripts/task-state-layout.c'))
    if elf is not None:
        symbols = reader.panic_qemu.elf_symbols(elf)
        expected = reader.compiled_observer_layout(elf, symbols)
        assert expected is not None and expected['layout'] == facts
    assert facts['cpu']['current'][0] != 8, 'This control requires the current queue layout.'
    commands = {
        'gdb-observer.cmd': reader.observer_commands(symbols, Path('fixture.bin'), False, facts),
        'gdb-context-observer.cmd': reader.context_observer_commands(symbols, facts),
    }
    negatives = []
    with tempfile.TemporaryDirectory(prefix='assert-observer-layout-') as temporary:
        directory = Path(temporary)
        def reset():
            (directory / 'observer-layout.json').write_text(json.dumps(expected))
            (directory / 'result.json').write_text(json.dumps(dict(scenario='warn')))
            for name, lines in commands.items():
                (directory / name).write_text('\n'.join(lines) + '\n')
        def reject(name, mutate, code):
            reset(); mutate()
            try:
                verifier.verify_observer_layout(directory, expected, symbols)
            except verifier.EvidenceError as error:
                assert str(error).split(':', 1)[0] == code, str(error)
                negatives.append(dict(name=name, rejection=code))
            else:
                raise AssertionError('Accepted mutant: ' + name)
        reset(); verifier.verify_observer_layout(directory, expected, symbols)
        # Independent small address map: the old offset contains a ticket word,
        # while the C-derived field identifies a task with distinct ID/lifecycle.
        slot, task = 2, 0x500000
        cpu = symbols['g_scheduler_cpus']['address'] + slot * facts['cpu']['size']
        memory = {cpu + 8: 0xe200e2000000000,
                  cpu + facts['cpu']['current'][0]: task,
                  task + facts['task']['id'][0]: 71,
                  task + facts['task']['lifecycle_generation'][0]: 103}
        for lines in commands.values():
            assert lines.count(f"set $sched_stride = {facts['cpu']['size']}") == 1
            assert lines.count(f"set $topology_stride = {topology['madt']['size']}") == 1
            current = next(line for line in lines if line.startswith('set $current = '))
            offset = int(re.search(r'\$sched_stride \+ ([0-9]+)\)', current)[1])
            pointer = memory[cpu + offset]
            for marker, value in (('SCHEDULER_TASK_ID=', 71), ('SCHEDULER_TASK_GENERATION=', 103)):
                line = next(line for line in lines if marker in line)
                offset = int(re.search(r'\$current \+ ([0-9]+)\)', line)[1])
                assert memory[pointer + offset] == value
        def changed_receipt(field):
            receipt = copy.deepcopy(expected)
            if field == 'elf': receipt['elf_sha256'] = '0' * 64
            else: receipt['layout']['cpu']['current'][0] = 8
            (directory / 'observer-layout.json').write_text(json.dumps(receipt))
        reject('wrong-elf', lambda: changed_receipt('elf'), 'OBSERVER_COMPILED_LAYOUT_MISMATCH')
        reject('stale-layout', lambda: changed_receipt('offset'), 'OBSERVER_COMPILED_LAYOUT_MISMATCH')
        reject('missing-layout', lambda: (directory / 'observer-layout.json').unlink(), 'MISSING_FILE')
        for name in commands:
            def stale_current(name=name):
                p = directory / name
                p.write_text(p.read_text().replace(
                    f"$sched_stride + {facts['cpu']['current'][0]})", '$sched_stride + 8)'))
            reject('stale-current-' + name, stale_current, 'OBSERVER_CURRENT_READ_MISMATCH')
            def stale_identity(name=name):
                p = directory / name
                p.write_text(p.read_text().replace(
                    f"$current + {facts['task']['lifecycle_generation'][0]})", '$current + 0)'))
            reject('stale-lifecycle-' + name, stale_identity, 'OBSERVER_TASK_READ_MISMATCH')
        reject('missing-context-script', lambda: (directory / 'gdb-context-observer.cmd').unlink(), 'MISSING_FILE')
    for name, symbol in (('wrong-array-extent', 'g_scheduler_cpus'),
                         ('wrong-topology-extent', 'g_cpus')):
        mismatched = copy.deepcopy(symbols)
        mismatched[symbol]['size'] -= 8
        try: reader.observer_offsets(mismatched, facts)
        except ValueError as error:
            assert str(error) == 'ASSERT_OBSERVER_LAYOUT_EXTENT'
            negatives.append(dict(name=name, rejection=str(error)))
        else: raise AssertionError('Accepted wrong CPU array extent')
    # Keep the historical controls and cover both sides of the compiled versions.
    assert (facts['schema'], facts['snapshot_schema']) == (6, 6)
    for name, field, value in (('stale-schema', 'schema', 4),
                               ('previous-schema', 'schema', facts['schema'] - 1),
                               ('unknown-schema', 'schema', facts['schema'] + 1),
                               ('wrong-snapshot-schema', 'snapshot_schema', 3),
                               ('older-snapshot-schema', 'snapshot_schema', 4),
                               ('previous-snapshot-schema', 'snapshot_schema', facts['snapshot_schema'] - 1),
                               ('unknown-snapshot-schema', 'snapshot_schema', facts['snapshot_schema'] + 1)):
        bad = copy.deepcopy(facts)
        bad[field] = value
        try: reader.observer_offsets(symbols, bad)
        except ValueError as error:
            assert str(error) == 'ASSERT_OBSERVER_LAYOUT_EXTENT'
            negatives.append(dict(name=name, rejection=str(error)))
        else: raise AssertionError('Accepted wrong observer schema: ' + name)
        try: task_state_readback.decode(bad, b'', 0, b'', {})
        except ValueError as error:
            assert str(error) == 'TASK_STATE_READBACK_LAYOUT_SCHEMA'
            negatives.append(dict(name='readback-' + name, rejection=str(error)))
        else: raise AssertionError('Accepted wrong readback schema: ' + name)
    legacy = copy.deepcopy(symbols)
    legacy['g_scheduler_cpus']['size'] = 32 * 152
    legacy['g_cpus']['size'] = 32 * 48
    historical = reader.observer_offsets(legacy)
    assert historical == (8, 8, reader.TASK_GENERATION_OFFSET)
    for lines in (reader.observer_commands(legacy, Path('fixture.bin'), False),
                  reader.context_observer_commands(legacy)):
        assert lines.count('set $sched_stride = 152') == 1
        assert lines.count('set $topology_stride = 48') == 1
    return dict(schema=1, status='PASS', current_observers=2, historical_offset=historical,
                negatives=negatives, current_offset=facts['cpu']['current'][0],
                layout=expected, elf_bound=elf is not None, new_vm_boots=0)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--elf', type=Path)
    parser.add_argument('--evidence', type=Path)
    args = parser.parse_args()
    result = run(args.elf)
    if args.evidence:
        args.evidence.mkdir(parents=True, exist_ok=False)
        E.write(args.evidence / 'result.json', result)
    print(json.dumps({key: result[key] for key in
                      ('status', 'current_observers', 'historical_offset', 'negatives', 'current_offset', 'elf_bound')}))
