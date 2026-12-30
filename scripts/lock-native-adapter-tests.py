#!/usr/bin/env python3
"""Causal controls for inherited source and configuration predicates."""
import copy
import hashlib
import subprocess
import tempfile
from pathlib import Path
from unittest.mock import patch

import memory_evidence as E
import lock_validator_current as C
import per_cpu_evidence as V
import runqueue_current as Q


def run():
    contract = C.contract()
    queue_contract = Q.contract() if Q.enabled() else None
    arch = V.module('verify-arch-contract')
    paths = ('kernel/src/drivers/usb/xhci/xhci.c',
             'kernel/src/drivers/usb/xhci/xhci_dma.h',
             'scripts/xhci-dma-codegen.py')
    inputs = {name: (E.ROOT/name).read_bytes() for name in paths}
    cases = []
    with tempfile.TemporaryDirectory(prefix='lock-native-controls-') as temporary:
        root = Path(temporary)
        for name, data in inputs.items():
            (root/name).parent.mkdir(parents=True, exist_ok=True)
            (root/name).write_bytes(data)
        with patch('device_cache_current.contract', return_value=contract):
            proof = arch.coherent_driver_sources(root)
        E.require(proof == {name: hashlib.sha256(data).hexdigest()
                            for name, data in inputs.items()}, 'LOCK_NATIVE_DMA_POSITIVE')
        for name in paths:
            (root/name).write_bytes(inputs[name]+b'\n/* unreviewed change */\n')
            with patch('device_cache_current.contract', return_value=contract):
                try:
                    arch.coherent_driver_sources(root)
                except arch.ValidationError as error:
                    E.require(error.code == 'COHERENT_DMA_SOURCE_CHANGED' and
                              error.detail == name, 'LOCK_NATIVE_DMA_NEGATIVE_REASON')
                else:
                    raise ValueError('LOCK_NATIVE_DMA_MUTATION_ACCEPTED')
            cases.append({'name': 'changed-source:'+name,
                          'reason': 'COHERENT_DMA_SOURCE_CHANGED'})
            (root/name).write_bytes(inputs[name])
        missing = copy.deepcopy(contract)
        name = paths[1]
        missing['promoted_sources'].pop(name, None)
        missing['immutable_reviewed_anchors'].pop(name, None)
        with patch('device_cache_current.contract', return_value=missing):
            try:
                arch.coherent_driver_sources(root)
            except arch.ValidationError as error:
                E.require(error.code == 'COHERENT_DMA_SOURCE_CHANGED' and
                          error.detail == name, 'LOCK_NATIVE_DMA_MISSING_REASON')
            else:
                raise ValueError('LOCK_NATIVE_UNBOUND_SOURCE_ACCEPTED')
        cases.append({'name': 'missing-source-binding',
                      'reason': 'COHERENT_DMA_SOURCE_CHANGED'})

    name = 'kernel/src/graphics/console.c'
    current = (E.ROOT/name).read_bytes()
    original = current.replace(
        b'static spinlock_t g_console_lock = SPINLOCK_INITIALIZER(LOCK_CLASS_CONSOLE);',
        b'static spinlock_t g_console_lock;', 1).replace(
        b'spinlock_init_named(&g_console_lock, LOCK_CLASS_CONSOLE);',
        b'spinlock_init(&g_console_lock);', 1)
    E.require(hashlib.sha256(original).hexdigest() ==
              contract['promoted_sources'][name]['baseline_sha256'],
              'LOCK_NATIVE_FORMAT_BASE_IDENTITY')
    expected = C.formatter_include_delta(name, original)
    E.require(expected == current, 'LOCK_NATIVE_FORMAT_POSITIVE')
    console_original_sha256 = hashlib.sha256(original).hexdigest()
    for label, changed in (
        ('wrong-console-class', current.replace(b'LOCK_CLASS_CONSOLE', b'LOCK_CLASS_SERIAL')),
        ('missing-console-initialization', current.replace(
            b'spinlock_init_named(&g_console_lock, LOCK_CLASS_CONSOLE);', b';')),
        ('unrelated-console-change', current+b'\n/* unrelated change */\n'),
        ('dead-include-restored', b'#include "../utils/utils.h"\n'+current)):
        E.require(changed != expected, 'LOCK_NATIVE_FORMAT_MUTATION_ACCEPTED')
        cases.append({'name': label, 'reason': 'exact authorized delta differs',
                      'fixture_sha256': hashlib.sha256(changed).hexdigest()})
    terminal = 'kernel/src/graphics/terminal.c'
    data = (E.ROOT/terminal).read_bytes()
    E.require(C.formatter_include_delta(terminal, data) == data,
              'LOCK_NATIVE_TERMINAL_CHANGED')

    paths = ('kernel/src/core/clock.c', 'kernel/src/core/interrupt_context.c',
             'kernel/src/core/switch.S', 'kernel/src/core/modal_session.c',
             'kernel/src/core/modal_ui.c', 'kernel/src/shell/commands/cmd_taskman.c',
             'kernel/src/shell/commands/cmd_taskmantest.c')
    originals = {name: subprocess.check_output(['git', 'show', C.BASE+':'+name], cwd=E.ROOT)
                 for name in paths}
    with tempfile.TemporaryDirectory(prefix='lock-native-fences-') as temporary:
        root = Path(temporary)
        import reschedule_current as ipi
        import wake_current as wake
        import remote_wake_current as remote
        import global_class_current as classes
        import idle_pull_current as idle
        import task_lifecycle_current as lifecycle
        import load_balance_current as placement
        import timer_bases_current as timers
        import queued_spinlock_current as queued
        import per_cpu_allocator_current as allocator
        import rcu_current as rcu
        parents = []
        lineage = [wake,ipi,remote,classes,idle,lifecycle,placement,timers,queued,allocator,rcu]
        for index, generation in enumerate(lineage):
            if queue_contract is not None and queue_contract['name']==generation.NAME:
                parents=[Q.FILE]+[ancestor.FILE for ancestor in lineage[:index]]
                break
        for name in parents:
            predecessor = root/name
            predecessor.parent.mkdir(parents=True, exist_ok=True)
            predecessor.write_bytes((E.ROOT/name).read_bytes())
        for name in paths:
            path = root/name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes((E.ROOT/name).read_bytes())
        def base_source(argv, **unused):
            E.require(argv[:3] == ['git', 'show', C.BASE+':'+argv[2].split(':',1)[1]],
                      'LOCK_NATIVE_TEST_BASE_COMMAND')
            return originals[argv[2].split(':',1)[1]]
        with patch.object(C, 'contract', return_value=contract), \
                patch.object(Q, 'contract', return_value=queue_contract), \
                patch.object(C.subprocess, 'check_output', side_effect=base_source):
            C.native_source_guard(paths, root)
            for name in paths:
                path = root/name
                data = path.read_bytes()
                mutation = (data.replace(b'LOCK_CLASS_', b'WRONG_CLASS_', 1)
                            if b'LOCK_CLASS_' in data else data+b'\n/* unreviewed edit */\n')
                path.write_bytes(mutation)
                try:
                    C.native_source_guard(paths, root)
                except ValueError as error:
                    E.require(str(error) == 'LOCK_NATIVE_SOURCE_DELTA: '+name,
                              'LOCK_NATIVE_SOURCE_NEGATIVE_REASON')
                else:
                    raise ValueError('LOCK_NATIVE_SOURCE_MUTATION_ACCEPTED')
                cases.append({'name':'native-fence:'+name,
                              'reason':'LOCK_NATIVE_SOURCE_DELTA: '+name})
                path.write_bytes(data)
            if queue_contract is not None and queue_contract['name'] == ipi.NAME:
                for name, reason in ((wake.FILE, 'LOCK_NATIVE_RESCHEDULE_PREDECESSOR'),
                                     (Q.FILE, 'LOCK_NATIVE_SNAPSHOT_PREDECESSOR')):
                    path = root/name
                    original = path.read_bytes()
                    path.write_bytes(original + b'\n')
                    try:
                        C.native_source_guard(paths, root)
                    except ValueError as error:
                        E.require(str(error) == reason, 'LOCK_NATIVE_PREDECESSOR_CONTROL_REASON')
                    else:
                        raise ValueError('LOCK_NATIVE_PREDECESSOR_CONTROL_ACCEPTED')
                    finally:
                        path.write_bytes(original)
                    cases.append({'name':'native-predecessor:'+name, 'reason':reason})
                for name in paths[-2:]:
                    with patch.dict(queue_contract['immutable_reviewed_anchors'], {name:'0'*64}):
                        try:
                            C.native_source_guard(paths, root)
                        except ValueError as error:
                            E.require(str(error) == 'LOCK_NATIVE_RESCHEDULE_TASKMAN_ANCHORS',
                                      'LOCK_NATIVE_TASKMAN_ANCHOR_CONTROL_REASON')
                        else:
                            raise ValueError('LOCK_NATIVE_TASKMAN_ANCHOR_CONTROL_ACCEPTED')
                    cases.append({'name':'native-wake-anchor:'+name, 'reason':'LOCK_NATIVE_RESCHEDULE_TASKMAN_ANCHORS'})

    configurations = []
    for flags, reason in (
        (['DEBUG_ASSERT=2', 'LOCK_VALIDATOR=0'], 'DEBUG_ASSERT must be 0 or 1'),
        (['DEBUG_ASSERT=1', 'LOCK_VALIDATOR=2'], 'LOCK_VALIDATOR must be 0 or 1'),
        (['DEBUG_ASSERT=0', 'LOCK_VALIDATOR=1'], 'LOCK_VALIDATOR=1 requires DEBUG_ASSERT=1')):
        argv = ['make', '-n', 'kernel.elf', *flags]
        result = subprocess.run(argv, cwd=E.ROOT, text=True, capture_output=True, timeout=30)
        E.require(result.returncode == 2 and reason in result.stderr and not result.stdout,
                  'LOCK_NATIVE_CONFIGURATION_ORACLE: '+reason)
        configurations.append({'argv': argv, 'exit': result.returncode,
                               'reason': reason, 'stderr': result.stderr})
    with tempfile.TemporaryDirectory(prefix='lock-host-adapter-') as temporary:
        area=Path(temporary)
        clock_adapter=V.module('clocksource-fixtures').device_adapter(area)
        E.require(clock_adapter['status']=='PASS' and len(clock_adapter['cases'])==6,
                  'LOCK_NATIVE_CLOCK_ADAPTER_COVERAGE')
        native=V.module('device-mapping-host')
        for name in ('kernel/src/memory/pmem.c','kernel/src/core/clocksource.c',
                     'kernel/src/core/pvclock.c'):
            path=area/name;original=path.read_bytes();path.write_bytes(original+b'\n/* changed source */\n')
            with patch.object(native,'ROOT',area):
                try:native.expected_summary('dma')
                except ValueError as error:
                    reason=str(error)
                    expected=('device hosted PMM observation source contract' if name.endswith('/pmem.c')
                              else 'device hosted clocksource production identity')
                    E.require(reason==expected,'LOCK_NATIVE_HOST_SOURCE_REASON')
                else:raise ValueError('LOCK_NATIVE_HOST_SOURCE_MUTATION_ACCEPTED')
            path.write_bytes(original)
            cases.append({'name':'changed-host-input:'+name,'reason':reason})
    return {'status': 'PASS', 'cases': cases, 'configurations': configurations,
            'clock_adapter':clock_adapter,
            'dma_inputs': proof, 'console_original_sha256': console_original_sha256,
            'authority': 'Source binding and exact delta controls; make dry-run guards only; zero builds or boots.'}
