#!/usr/bin/env python3
"""Storage-bound controls; no synthetic stream receives workload credit."""
import argparse
import ast
import copy
import hashlib
import importlib.util
import json
import os
from pathlib import Path
from types import SimpleNamespace


def module(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    value = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(value)
    return value


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--originals', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    scripts = Path(__file__).parent
    baseline = module(scripts / 'verify-concurrency-baseline.py', 'storage_baseline')
    reference = module(scripts / 'verify-serial-workload-reference.py', 'storage_reference')
    os.environ['TASK_STATE_CONTRACT'] = 'task-state-serialization'
    cases = []

    def test(label, function, row, accepted):
        try:
            function(copy.deepcopy(row))
        except ValueError:
            assert not accepted, label
        else:
            assert accepted, label
        cases.append(dict(case=label, accepted=accepted))

    common = dict(schema=5, cpus=24, dropped=0, invalid=0, events=33031,
                  event_capacity=65536, account_capacity=65536)
    current = lambda s: baseline.verify_recording_storage(s, workload_event_capacity=65536)
    test('current-observed-population', current, common, True)
    test('current-exact-limit', current, dict(common, events=65536), True)
    for label, changed in [('dropped', dict(dropped=1)), ('invalid', dict(invalid=1)),
                           ('overflow', dict(events=65537)), ('wrong-capacity', dict(event_capacity=32768)),
                           ('wrong-accounting', dict(account_capacity=8192))]:
        test('current-' + label, current, dict(common, **changed), False)
    test('legacy-does-not-accept-new-bound', baseline.verify_recording_storage, common, False)
    test('legacy-bound', baseline.verify_recording_storage,
         dict(common, event_capacity=32768, events=32768), True)
    hashes = []
    for revision in sorted(reference.REFERENCES):
        original = args.originals / revision[:8] / 'source/scripts/verify-concurrency-baseline.py'
        text = original.read_text()
        assert reference.reader_storage_profile(text, revision, 32768) == text
        adapted = reference.reader_storage_profile(text, revision, 65536)
        old_lines, new_lines = text.splitlines(), adapted.splitlines()
        assert len(old_lines) == len(new_lines)
        changed = [(a, b) for a, b in zip(old_lines, new_lines) if a != b]
        assert len(changed) == 1 and changed[0][0].replace('== 32768', '== 65536') == changed[0][1]
        # Execute the actual unchanged admission predicate with its one bound
        # adapted. Other source/clock/workload gates require full raw replay.
        tree = ast.parse(adapted)
        guards = [node for node in ast.walk(tree) if isinstance(node, ast.Expr) and
                  isinstance(node.value, ast.Call) and isinstance(node.value.func, ast.Attribute) and
                  node.value.func.attr == 'require' and len(node.value.args) > 1 and
                  isinstance(node.value.args[1], ast.Constant) and
                  node.value.args[1].value == 'observer overflow/drop/invalid admission']
        assert len(guards) == 1
        code = compile(ast.Module(body=guards, type_ignores=[]), str(original), 'exec')
        account = 8192 if revision.startswith('0797bbbf') else 65536

        def validate(row):
            exec(code, dict(s=row, session=row, capacity=account,
                            E=SimpleNamespace(require=reference.require)))

        row = dict(common, account_capacity=account)
        test(revision[:8] + '-observed', validate, row, True)
        test(revision[:8] + '-exact', validate, dict(row, events=65536), True)
        for key, val in [('events', 65537), ('dropped', 1), ('invalid', 1), ('event_capacity', 32768)]:
            test(revision[:8] + '-' + key, validate, dict(row, **{key: val}), False)
        hashes.append(dict(reference=revision, original=hashlib.sha256(text.encode()).hexdigest(),
                           adapted=hashlib.sha256(adapted.encode()).hexdigest()))
    (args.output / 'receipt.json').write_text(json.dumps(dict(status='PASS', cases=cases,
        readers=hashes, authority='Actual storage predicates and exact one-comparison reader adaptation only'),
        indent=2) + '\n')
    print('PASS storage predicates', len(cases))


if __name__ == '__main__':
    main()
