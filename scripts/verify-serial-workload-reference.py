#!/usr/bin/env python3
"""W1 transport plus the identified historical reference's unchanged reader."""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import sys
from serial_workload_control import envelope, require
import workload_measurement as M
import workload_grub_text

REFERENCES = {'0797bbbf1232528d6265d37a1150e81ede463afe',
              'c9ad7dbb884774e8b4638627bf5e35fb130de1ba',
              '3e7f87cf37d2aaa6614a243f497c970ee3533bef'}


def source_binding(args):
    registry = json.loads(Path(__file__).with_name('serial-workload-references.json').read_text())
    require(args.reference in REFERENCES and registry['schema'] == 1, 'REFERENCE_REGISTRY')
    registered = registry['references'][args.reference]
    require(args.source_id in registered['derivatives'], 'REFERENCE_UNREGISTERED_DERIVATIVE')
    derived = registered['derivatives'][args.source_id]
    original, source = args.reference_source.resolve(), args.source.resolve()
    require(original != source, 'REFERENCE_ORIGINAL_AND_DERIVED_TREES')

    def digest(path):
        require(path.is_file() and not path.is_symlink(), 'REFERENCE_SOURCE_FILE ' + str(path))
        return hashlib.sha256(path.read_bytes()).hexdigest()

    manifest = original.parent / 'manifest.json'
    require(digest(manifest) == registered['original_manifest_sha256'], 'REFERENCE_ORIGINAL_MANIFEST')
    original_record = json.loads(manifest.read_text())
    require(original_record['reference'] == args.reference and
            original_record['tree'] == registered['tree'], 'REFERENCE_ORIGINAL_GIT_IDENTITY')

    def inventory(folder, generated=False):
        values = {}
        for path in folder.rglob('*'):
            require(not path.is_symlink(), 'REFERENCE_SOURCE_SYMLINK')
            if not path.is_file():
                continue
            name = path.relative_to(folder).as_posix()
            if generated and (name.startswith('artifacts/') or '__pycache__' in path.parts or
                    path.suffix in ('.o', '.d', '.su', '.pyc') or
                    name in ('kernel.elf', 'hobbyos.img', 'BOOTX64.EFI', 'bootx64.so')):
                continue
            values[name] = digest(path)
        return values

    require(inventory(original) == original_record['files'], 'REFERENCE_ORIGINAL_SOURCE_DRIFT')
    receipt_path, adaptation_path = source.parent / 'receipt.json', source.parent / 'adaptation.json'
    require(digest(receipt_path) == derived['build_receipt_sha256'], 'REFERENCE_BUILD_RECEIPT')
    require(digest(adaptation_path) == derived['adaptation_sha256'], 'REFERENCE_ADAPTATION_RECEIPT')
    build, adaptation = json.loads(receipt_path.read_text()), json.loads(adaptation_path.read_text())
    require(build['reference'] == adaptation['reference'] == args.reference and
            build['source_id'] == args.source_id and build['status'] == 'PASS_CANONICAL_BUILD_AND_STACK',
            'REFERENCE_BUILD_IDENTITY')
    expected = dict(original_record['files'])
    expected.update(adaptation['rx']['adapted'])
    expected.update(adaptation['after'])
    expected.update(derived['validation_extra_files'])
    require(inventory(source, True) == expected, 'REFERENCE_UNDECLARED_DERIVATIVE_CHANGE')
    for name in ('kernel.elf', 'BOOTX64.EFI', 'hobbyos.img'):
        require(digest(source / name) == build['artifacts'][name]['sha256'] and
                (source / name).stat().st_size == build['artifacts'][name]['bytes'],
                'REFERENCE_DERIVATIVE_ARTIFACT ' + name)
    identity = hashlib.sha256()
    paths = [Path('makefile'), Path('scripts/serial-build-id.py')]
    for directory in ('kernel', 'shared', 'bootloader'):
        paths.extend(p.relative_to(source) for p in (source / directory).rglob('*')
                     if p.suffix in ('.c', '.h', '.S', '.ld'))
    for path in sorted(paths):
        identity.update(path.as_posix().encode() + b'\0' + bytes.fromhex(digest(source / path)))
    require(identity.hexdigest()[:16] == args.source_id, 'REFERENCE_DERIVATIVE_SOURCE_ID')
    capacity = derived.get('recording_event_capacity', 32768)
    require(capacity in (32768, 65536), 'REFERENCE_EVENT_STORAGE_PROFILE')
    profile = derived.get('measurement_profile', 'legacy')
    require(profile in ('legacy', M.PROFILE) and
            getattr(args, 'measurement_profile', 'legacy') == profile, 'REFERENCE_MEASUREMENT_PROFILE')
    if profile != 'legacy':
        require('SERIAL_WORKLOAD_MEASURE=1' in build['flags'] and
                adaptation.get('measurement', {}).get('profile') == profile,
                'REFERENCE_MEASUREMENT_BINDING')
    storage = {}
    if capacity != 32768:
        require(build.get('recording_event_capacity') == capacity and
                adaptation.get('event_storage', {}).get('capacity') == capacity,
                'REFERENCE_EVENT_STORAGE_BINDING')
        storage = dict(recording_event_capacity=capacity,
                       classification=adaptation['classification'])
    return dict(reference=args.reference, original_tree=registered['tree'],
                original_manifest_sha256=registered['original_manifest_sha256'],
                build_receipt_sha256=derived['build_receipt_sha256'],
                adaptation_sha256=derived['adaptation_sha256'],
                changed_paths=sorted(name for name, value in expected.items()
                                     if original_record['files'].get(name) != value),
                policy='Original source-bound reader plus exact registered derivative; all measurement checks unchanged',
                **({'measurement_profile': profile} if profile != 'legacy' else {}),
                **storage)


def reader_storage_profile(text, reference, capacity):
    """Change only the exact storage bound for an authenticated new derivative.

    Historical files remain immutable. No record, clock, population, coverage
    or overflow predicate is removed. Legacy profiles execute identical bytes.
    """
    require(reference in REFERENCES and capacity in (32768, 65536), 'REFERENCE_READER_PROFILE')
    if capacity == 32768:
        return text
    variable = 's' if reference.startswith('0797bbbf') else 'session'
    before = variable + "['event_capacity'] == 32768"
    require(text.count(before) == 1, 'REFERENCE_READER_STORAGE_ANCHOR')
    return text.replace(before, variable + "['event_capacity'] == 65536", 1)


def replay(args):
    require(args.reference in REFERENCES and args.cpus == 24, 'REFERENCE_IDENTITY')
    provenance = source_binding(args)
    data = args.serial.read_bytes()
    control = json.loads(args.control_receipt.read_text())
    require(control['stage'] == 'DONE' and control['source_id'] == args.source_id and
            control['cpus'] == args.cpus and control['environment'] == ('physical' if args.physical else 'qemu'),
            'REFERENCE_COLLECTION_RECEIPT')
    transport = envelope(data, args.source_id, args.cpus, control['requests'])
    require(transport == control['result'], 'REFERENCE_TRANSPORT_REPLAY_DIFFERS')
    text, prelude = workload_grub_text.decode(data, control, args.source_id)
    lines = text.splitlines()
    profile = provenance.get('measurement_profile', 'legacy')
    require(profile != 'legacy' or not any('[WORKLOAD_MEASURE]' in s or '[WINDOW]' in s for s in lines),
            'REFERENCE_UNSELECTED_MEASUREMENT_PROFILE')
    require(not any(token in line for line in lines for token in
                   ('[KERNEL][PANIC]', '[PANIC]', '[EXCEPTION]', '[ASSERT][FATAL]',
                    '[HARNESS][', '[MEASURE]', '[SERIAL_PROOF]', '@H2 ', '[IRQ_LATENCY]')),
            'REFERENCE_FAULT_OR_MIXED_PROFILE')
    topology = sorted((int(m[1]), int(m[2]), m[3]) for line in lines if
                      (m := re.match(r'^\[SMP\]\[CPU\] ONLINE slot=(\d+) apic=(\d+) role=(BSP|AP)\b', line)))
    require([r[0] for r in topology] == list(range(args.cpus)) and
            len({r[1] for r in topology}) == args.cpus and
            sum(r[2] == 'BSP' for r in topology) == 1, 'REFERENCE_CPU_IDENTITIES')
    for marker in [f'[IRQ][CPU_READY_SUMMARY] expected={args.cpus} ready={args.cpus} failed=0 waiting=0 deadline_us=10000000 abort=0',
                   f'[SCHED][BOOT] START_OK online={args.cpus} discovered={args.cpus} failed=0',
                   '[KERNEL] Entering Main Loop.']:
        require(sum(line.startswith(marker) for line in lines) == 1, 'REFERENCE_BOOT_GATE ' + marker)

    # Separate process and the reference's own module directory: no current
    # clock/scheduler parser is silently applied to an older schema.
    # Run the unchanged historical source-bound reader against its exact tree.
    # source_binding independently authenticates every permitted derivative
    # change and the built artifacts; it never relaxes the historical guards.
    scripts = args.reference_source.resolve() / 'scripts'
    require(scripts.is_dir(), 'REFERENCE_READER_DIRECTORY')
    sys.path.insert(0, str(scripts))
    for key in list(os.environ):
        if key.endswith('_CONTRACT'):
            del os.environ[key]
    if not args.reference.startswith('0797bbbf'):
        import per_cpu_evidence
        per_cpu_evidence.module('reschedule-ipi').inherited()
    selectors = {k: v for k, v in sorted(os.environ.items()) if k.endswith('_CONTRACT')}
    path = scripts / 'verify-concurrency-baseline.py'
    spec = importlib.util.spec_from_file_location('reference_baseline', path)
    reader = importlib.util.module_from_spec(spec)
    original_reader = path.read_text()
    capacity = provenance.get('recording_event_capacity', 32768)
    effective_reader = reader_storage_profile(original_reader, args.reference, capacity)
    exec(compile(effective_reader, str(path), 'exec'), reader.__dict__)
    import clocksource_evidence
    selection = clocksource_evidence.boot(text, args.cpus)
    require(not args.physical or selection['source'] in (1, 4), 'REFERENCE_PHYSICAL_CLOCK')
    workloads = []
    for index, stream in enumerate(transport['streams']):
        segment = data[stream['start']:stream['end']].decode('ascii').splitlines()
        if profile == M.PROFILE:
            segment, decoding = M.decode(segment)
        name = stream['command'].split()[1]
        reduced = reader.reduce_workload(segment, name, args.cpus, True, 32)
        reader.reference_boot_binding(reduced, selection)
        require(reduced['functional_status'] == reduced['coverage_status'] == 'PASS',
                'REFERENCE_FUNCTIONAL_COVERAGE ' + name)
        require(reduced['workers'] == (96, 4, 28)[index], 'REFERENCE_WORKER_POPULATION')
        if index == 0:
            require(reduced['operations'] == 96 * 16777216, 'REFERENCE_FIXED_WORK')
        if profile == M.PROFILE:
            require(reduced['session']['generation'] == index + 1, 'REFERENCE_WINDOW_GENERATION')
            classes = args.reference_source / 'kernel/src/core/lock_classes.h'
            names = re.findall(r' X\([A-Z0-9_]+, "([a-z-]+)"\)', classes.read_text())
            require(len(names) == (39 if args.reference.startswith('0797bbbf') else 42),
                    'REFERENCE_WINDOW_CLASS_INVENTORY')
            reduced['window'] = M.isolated_window(segment, index+1, reduced['session']['source'],
                                                  reduced['worker_rows'], names)
            reduced['wire_decoding'] = decoding
        workloads.append(reduced)
    return dict(status='PASS_ADAPTED_REFERENCE_THREE_WORKLOADS_AND_REPLAY', schema=1,
                reference=args.reference, source_id=args.source_id,
                classification=provenance.get('classification', 'RX_AND_BOUNDED_BOOTSTRAP_FOLLOWUP_REFERENCE'),
                source_provenance=provenance,
                reader_sha256=hashlib.sha256(path.read_bytes()).hexdigest(), selectors=selectors,
                serial_sha256=hashlib.sha256(data).hexdigest(), serial_bytes=len(data),
                environment='physical' if args.physical else 'qemu', transport=transport,
                clock_qualification=selection, workloads=workloads,
                **({'measurement_profile': profile} if profile != 'legacy' else {}),
                **({'pre_command_serial': prelude} if prelude is not None else {}),
                **(dict(reader_storage_adaptation=dict(event_capacity=capacity,
                    original_sha256=hashlib.sha256(original_reader.encode()).hexdigest(),
                    executed_sha256=hashlib.sha256(effective_reader.encode()).hexdigest(),
                    changed_predicates=1)) if capacity != 32768 else {}),
                authority='Identified derivative only; no paired comparison or C12 closure')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('serial', type=Path)
    parser.add_argument('--control-receipt', type=Path, required=True)
    parser.add_argument('--source-id', required=True)
    parser.add_argument('--source', type=Path, required=True)
    parser.add_argument('--reference-source', type=Path, required=True,
                        help='Exact original source, with its pinned manifest.json in the parent directory')
    parser.add_argument('--reference', required=True)
    parser.add_argument('--cpus', type=int, default=24)
    parser.add_argument('--physical', action='store_true')
    parser.add_argument('--measurement-profile', choices=('legacy', M.PROFILE), default='legacy')
    print(json.dumps(replay(parser.parse_args()), indent=2))
