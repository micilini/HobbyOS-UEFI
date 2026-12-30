#!/usr/bin/env python3
"""Closed parser-provenance compatibility, with actual recomputed AST controls."""
import argparse
import copy
import hashlib
import importlib.util
import json
from pathlib import Path
import platform


def run(evidence=None):
    path = Path(__file__).with_name('test-workload-ast-format.py')
    spec = importlib.util.spec_from_file_location('ast_format_controls', path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    actual = module.run(evidence)
    assert actual['parser'] == platform.python_version()
    seed = dict(schema=1, status='PASS', guest_boots=0,
                sources={str(path.name): hashlib.sha256(path.read_bytes()).hexdigest()},
                cases={'ast-format': actual, 'consumer-boundaries': {'status': 'PASS'},
                       'readback': {'status': 'PASS'}, 'panic-boundary': {'status': 'PASS'}})
    before = json.dumps(seed, sort_keys=True)
    exact = module.compare_harness_receipts(seed, seed)
    assert exact['collection_parser'] == exact['replay_parser'] == platform.python_version()
    assert not exact['parser_changed']
    alternate = copy.deepcopy(seed)
    modeled_parser = '3.13.5' if platform.python_version() != '3.13.5' else '3.12.3'
    alternate['cases']['ast-format']['parser'] = modeled_parser
    modeled = module.compare_harness_receipts(seed, alternate)
    assert modeled['collection_parser'] == platform.python_version()
    assert modeled['replay_parser'] == modeled_parser and modeled['parser_changed']
    assert exact['semantic_sha256'] == modeled['semantic_sha256']
    assert before == json.dumps(seed, sort_keys=True)
    rejected = []

    def reject(name, change):
        changed = copy.deepcopy(alternate)
        change(changed)
        try:
            module.compare_harness_receipts(seed, changed)
        except ValueError as error:
            assert str(error).startswith('TASK_STATE_HARNESS_')
            rejected.append(dict(name=name, reason=str(error)))
        else:
            raise AssertionError('Accepted unrelated receipt change: ' + name)

    reject('unknown-root', lambda r: r.update(candidate='foreign'))
    reject('missing-root', lambda r: r.pop('guest_boots'))
    reject('wrong-schema', lambda r: r.update(schema=2))
    reject('boolean-schema', lambda r: r.update(schema=True))
    reject('foreign-source', lambda r: r['sources'].update({path.name: '0'*64}))
    reject('unknown-source', lambda r: r['sources'].update(extra='0'*64))
    reject('source-omitted', lambda r: r.update(sources={}))
    reject('unknown-case', lambda r: r['cases'].update(extra={}))
    reject('missing-case', lambda r: r['cases'].pop('readback'))
    reject('changed-readback', lambda r: r['cases']['readback'].update(candidate='foreign'))
    reject('changed-boundary', lambda r: r['cases']['panic-boundary'].update(status='FAIL'))
    reject('guest-credit', lambda r: r.update(guest_boots=1))
    for key, value in [('format', 'foreign'), ('parser', 'historical'),
                       ('omission_mutant_rejected', False), ('signature_controls', 2),
                       ('second_interpreter_executed', True), ('scope', 'foreign')]:
        reject('changed-'+key, lambda r, k=key, v=value: r['cases']['ast-format'].update({k: v}))
    reject('unknown-ast-field', lambda r: r['cases']['ast-format'].update(extra=True))
    reject('missing-parser', lambda r: r['cases']['ast-format'].pop('parser'))
    reject('changed-population', lambda r: r['cases']['ast-format']['modes'][0].update(positive=99))
    reject('boolean-population', lambda r: r['cases']['ast-format']['modes'][0].update(positive=True))
    reject('omitted-mode', lambda r: r['cases']['ast-format']['modes'].pop())
    reject('changed-mode', lambda r: r['cases']['ast-format']['modes'][0].update(mode='foreign'))
    reject('foreign-projection', lambda r: r['cases']['ast-format']['modes'][0].update(
        retained_sources=[dict(path='foreign', source_sha256='0'*64, projection_sha256='0'*64)]))
    reject('missing-projection-field', lambda r: r['cases']['ast-format']['modes'][0].update(
        retained_sources=[dict(path='foreign')]))
    return dict(schema=1, status='PASS', actual_parser=platform.python_version(),
                actual_ast_controls=actual, exact=exact, modeled_provenance_difference=modeled,
                second_interpreter_executed=False, negative_controls=rejected,
                source_sha256=hashlib.sha256(path.read_bytes()).hexdigest(),
                test_sha256=hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
                guest_boots=0, historical_receipt_overwritten=False)


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--evidence', type=Path)
    args = parser.parse_args()
    print(json.dumps(run(args.evidence), sort_keys=True))
