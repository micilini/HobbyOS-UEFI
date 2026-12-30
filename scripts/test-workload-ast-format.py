#!/usr/bin/env python3
"""Check explicit AST formatting without relaxing workload source predicates."""
import argparse
import ast
import copy
import hashlib
import importlib.util
import json
from pathlib import Path
import platform
import re
import types

import workload_consumer_revision as W


def compare_harness_receipts(collected, replayed):
    """Compare recomputed controls; only parser provenance may differ.

    The caller executes the controls and checks their current source closure.
    This function never supplies a historical parser value to that execution.
    Schema 1 receipts stay immutable; the compatibility result has its own
    version and records both environments. No other field is normalized.
    """
    def require(ok, reason):
        if not ok:
            raise ValueError('TASK_STATE_HARNESS_' + reason)

    roots = {'schema', 'status', 'cases', 'sources', 'guest_boots'}
    cases = {'consumer-boundaries', 'readback', 'panic-boundary', 'ast-format'}
    fields = {'status', 'parser', 'format', 'modes', 'omission_mutant_rejected',
              'signature_controls', 'second_interpreter_executed', 'scope'}
    for receipt in (collected, replayed):
        require(type(receipt) is dict and set(receipt) == roots, 'RECEIPT_SCHEMA')
        require(type(receipt['schema']) is int and receipt['schema'] == 1 and
                receipt['status'] == 'PASS' and
                type(receipt['guest_boots']) is int and receipt['guest_boots'] == 0,
                'RECEIPT_SCHEMA')
        require(type(receipt['cases']) is dict and set(receipt['cases']) == cases,
                'RECEIPT_SCHEMA')
        value = receipt['cases']['ast-format']
        require(type(value) is dict and set(value) == fields, 'AST_SCHEMA')
        require(type(value['parser']) is str and
                re.fullmatch(r'[0-9]+\.[0-9]+\.[0-9]+(?:[abrc][0-9]*)?', value['parser']),
                'PARSER_PROVENANCE')
        require(value['status'] == 'PASS' and value['format'] == W.PROJECTION_FORMAT and
                value['omission_mutant_rejected'] is True and
                value['signature_controls'] == 3 and
                value['second_interpreter_executed'] is False, 'AST_SCHEMA')
        require(type(value['modes']) is list and len(value['modes']) == 2, 'AST_SCHEMA')
        for mode, name in zip(value['modes'],
                ('installed-interpreter', 'explicit-empty-interface-model')):
            require(type(mode) is dict and set(mode) ==
                    {'mode', 'positive', 'negatives', 'retained_sources'} and
                    mode['mode'] == name, 'AST_SCHEMA')
            require(type(mode['retained_sources']) is list and all(
                    type(row) is dict and set(row) ==
                    {'path', 'source_sha256', 'projection_sha256'}
                    for row in mode['retained_sources']), 'AST_SCHEMA')
        require(type(receipt['sources']) is dict and receipt['sources'] and all(
                type(path) is str and type(digest) is str and
                re.fullmatch(r'[0-9a-f]{64}', digest)
                for path, digest in receipt['sources'].items()), 'SOURCE_SCHEMA')
    left, right = copy.deepcopy(collected), copy.deepcopy(replayed)
    collection_parser = left['cases']['ast-format'].pop('parser')
    replay_parser = right['cases']['ast-format'].pop('parser')
    # Canonical JSON preserves numeric/boolean distinctions that Python's
    # ordinary container equality would otherwise equate.
    encode = lambda value: json.dumps(value, sort_keys=True, separators=(',', ':'),
                                      allow_nan=False).encode()
    require(encode(left) == encode(right), 'CONTROL_DRIFT')
    return dict(schema=1, policy='task-state-harness-parser-provenance-v1',
                collection_parser=collection_parser, replay_parser=replay_parser,
                parser_changed=collection_parser != replay_parser,
                semantic_sha256=hashlib.sha256(encode(left)).hexdigest(),
                normalized_fields=['cases.ast-format.parser'])


def load_controls():
    path = Path(__file__).with_name('test-workload-consumer-revision.py')
    spec = importlib.util.spec_from_file_location('workload_format_controls', path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def current_source_reference(evidence):
    """Use the current collection when the deleted archive is outside scope."""
    import wake_current
    E=W.E
    area=Path(evidence)/'harness-revisions/current-workload'
    reference=json.loads((area/'projection-reference.json').read_text())
    E.require(set(reference)=={'schema','domain','parser','collection_checkpoint_sha256','sources'} and
              type(reference['schema']) is int and reference['schema']==1 and
              reference['domain']=='CURRENT_COLLECTION' and
              type(reference['parser']) is str and re.fullmatch(r'[0-9]+\.[0-9]+\.[0-9]+',reference['parser']),
              'WORKLOAD_AST_CURRENT_REFERENCE_SCHEMA')
    checkpoint=json.loads((area/'collection-checkpoint.json').read_text())
    E.require(E.sha(area/'collection-checkpoint.json')==reference['collection_checkpoint_sha256'] and
              checkpoint['head']==wake_current.selected_contract().BASE and
              checkpoint['tree']==wake_current.selected_contract().TREE and
              checkpoint['build_input_sha256']==E.identity(E.manifest()),
              'WORKLOAD_AST_CURRENT_COLLECTION')
    records=reference['sources']
    E.require(type(records) is list and len(records)==len(W.FUNCTIONS) and all(
        type(row) is dict and set(row)=={'path','source_sha256','projection_sha256'} for row in records) and
        {row['path'] for row in records}==set(W.FUNCTIONS), 'WORKLOAD_AST_CURRENT_SOURCE_SET')
    rows={row['path']:row for row in checkpoint['files']}
    expected={}
    for row in records:
        name=row['path'];source=area/'source-before'/name
        E.require(E.sha(source)==E.sha(E.ROOT/'scripts'/name)==row['source_sha256']==
                  rows['scripts/'+name]['sha256'] and
                  type(row['projection_sha256']) is str and
                  re.fullmatch(r'[0-9a-f]{64}',row['projection_sha256']),
                  'WORKLOAD_AST_CURRENT_SOURCE')
        expected[name]=row['projection_sha256']
    return area,expected


def run(evidence=None):
    native_ast = W.ast
    native_dump = ast.dump
    # This adapter models the documented formatting interface, not a second
    # Python grammar. Its omission branch is independently asserted below.
    def formatting_interface(node, annotate_fields=True, include_attributes=False,
                             *, indent=None, show_empty=False):
        options = dict(annotate_fields=annotate_fields,
                       include_attributes=include_attributes, indent=indent)
        import inspect
        if 'show_empty' in inspect.signature(native_dump).parameters:
            return native_dump(node, show_empty=show_empty, **options)
        text = native_dump(node, **options)
        if show_empty:
            return text
        return re.sub(r'(?:\b\w+=\[\], |, \w+=\[\]|\b\w+=\[\])', '', text)

    specimen = ast.parse('def sample(a):\n    return a\n')
    assert formatting_interface(specimen) != formatting_interface(specimen, show_empty=True)
    controls = load_controls()
    runs = []
    real = None
    if evidence:
        if __import__('wake_current').enabled():
            real=current_source_reference(evidence)
        else:
            if __import__('task_state_current').enabled():
                history=__import__('task_state_history')
                history.verify(evidence)
                evidence=history.root(evidence)
            area = Path(evidence) / W.RELATIVE
            receipt = json.loads((area/'statistics-consumer-revision.json').read_text())
            expected = {r['path'].split('/')[-1]:r['unchanged_projection_sha256']
                        for r in receipt['proof']['sources']}
            assert expected == {
                'lock-validator.py':'f2311c2bf52be5fabe16879dab0c3d60ee5f93bcda5533e6fdb2c47a245eabd2',
                'tsc_statistics_successor.py':'999d7adba1713c91628a764584a4448e99ba15827b85712d7e42da26228d17b5'}
            real = area, expected
    try:
        for label, module in [('installed-interpreter', native_ast),
                              ('explicit-empty-interface-model', types.SimpleNamespace(
                                  parse=ast.parse, FunctionDef=ast.FunctionDef,
                                  dump=formatting_interface))]:
            W.ast = module
            result = controls.run()
            rows = []
            if real:
                area, expected = real
                for name, function in W.FUNCTIONS.items():
                    source = (area/'source-before'/name).read_bytes()
                    projection = W.projection(source, function)
                    digest = hashlib.sha256(repr(projection).encode()).hexdigest()
                    assert digest == expected[name], (label, name, digest)
                    rows.append(dict(path=name, source_sha256=hashlib.sha256(source).hexdigest(),
                                     projection_sha256=digest))
            runs.append(dict(mode=label, positive=result['positive'],
                             negatives=len(result['negative_controls']), retained_sources=rows))
        # Causal omission: changing only the formatter back to its new default
        # must lose the retained representation even though parsing is identical.
        omitted = formatting_interface(specimen)
        explicit = W.receipt_dump(specimen)
        assert omitted != explicit
        signature_source = b'def plan(evidence):\n    return 1\n'
        for source in (signature_source.replace(b'plan(evidence)', b'plan(evidence, extra=1)'),
                       signature_source.replace(b'def plan', b'@changed\ndef plan'),
                       signature_source.replace(b'plan(evidence):', b'plan(evidence) -> int:')):
            try:
                changed = W.projection(source, 'plan')
                assert changed != W.projection(signature_source, 'plan')
            except ValueError as error:
                assert str(error) == 'WORKLOAD_REVISION_FUNCTION_SIGNATURE'
    finally:
        W.ast = native_ast
    return dict(status='PASS', parser=platform.python_version(), format=W.PROJECTION_FORMAT,
                modes=runs, omission_mutant_rejected=True, signature_controls=3,
                second_interpreter_executed=False,
                scope='Actual installed parser and actual comparison; separate formatting-interface model. No guest boots or historical receipt rewrites.')


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--evidence', type=Path)
    args = parser.parse_args()
    print(json.dumps(run(args.evidence), sort_keys=True))
