"""Verify a preserved workload plan across an isolated plan-consumer revision."""
import ast
import hashlib
import inspect
import json
from pathlib import Path
import memory_evidence as E

RELATIVE = 'harness-revisions/focal-plan'
FUNCTIONS = {'lock-validator.py': 'plan',
             'tsc_statistics_successor.py': 'calibration_capture'}

# Receipt schema 1 uses the Python 3.12 dump representation: optional empty
# lists are explicit. Python 3.13 changed only this formatting default.
# Parsing and semantic comparison still use the same actual interpreter for
# both sources; a different grammar is not accepted by ignoring AST fields.
PROJECTION_FORMAT = 'ast-dump-explicit-empty-lists-v1'


def receipt_dump(node):
    options = {'include_attributes': False}
    if 'show_empty' in inspect.signature(ast.dump).parameters:
        options['show_empty'] = True
    return ast.dump(node, **options)


def projection(source, function):
    tree = ast.parse(source)
    matches = [node for node in tree.body if isinstance(node, ast.FunctionDef) and node.name == function]
    E.require(len(matches) == 1, 'WORKLOAD_REVISION_FUNCTION_BOUNDARY')
    signature = receipt_dump(matches[0].args)
    E.require(not matches[0].decorator_list and matches[0].returns is None,
              'WORKLOAD_REVISION_FUNCTION_SIGNATURE')
    tree.body = [node for node in tree.body if node is not matches[0]]
    return signature, receipt_dump(tree)


def check(original, current, before, after):
    E.require(set(original) == set(current) and 'consumers' in original and
              {k:v for k,v in original.items() if k != 'consumers'} ==
              {k:v for k,v in current.items() if k != 'consumers'},
              'WORKLOAD_REVISION_PLAN_DRIFT')
    E.require(set(original['consumers']) == set(current['consumers']) == set(FUNCTIONS) and
              set(before) == set(after) == set(FUNCTIONS), 'WORKLOAD_REVISION_SOURCE_CLOSURE')
    rows = []
    for name, function in FUNCTIONS.items():
        old = hashlib.sha256(before[name]).hexdigest()
        new = hashlib.sha256(after[name]).hexdigest()
        E.require(original['consumers'][name] == old and current['consumers'][name] == new,
                  'WORKLOAD_REVISION_SOURCE_BYTES')
        prior = projection(before[name], function); revised = projection(after[name], function)
        E.require(prior == revised, 'WORKLOAD_REVISION_UNRELATED_SOURCE_CHANGE')
        rows.append(dict(path='scripts/'+name, original_sha256=old, current_sha256=new,
            excluded_function_body=function,
            unchanged_projection_sha256=hashlib.sha256(repr(prior).encode()).hexdigest()))
    return dict(status='PASS_EXACT_UNCHANGED_WORKLOAD_CONSUMERS', sources=rows,
        new_guest_boots=0, original_plan_mutated=False,
        scope='Only plan composition and this declaration-validation call change. Every other top-level statement, function, signature and workload field is identical. Current plan controls and current raw workload verification remain mandatory.')


def expected(evidence, original, current):
    evidence = Path(evidence); area = evidence/RELATIVE
    before = {name:(area/'source-before'/name).read_bytes() for name in FUNCTIONS}
    after = {name:(E.ROOT/'scripts'/name).read_bytes() for name in FUNCTIONS}
    proof = check(original, current, before, after)
    return dict(schema=1, proof=proof,
        original_plan_sha256=E.sha(evidence/'native-statistics-calibration-successor.json'),
        build_input_sha256=E.identity(E.manifest()),
        helper_sha256=E.sha(E.ROOT/'scripts/workload_consumer_revision.py'))


def verify(evidence, original, current):
    value = expected(evidence, original, current)
    E.require(json.loads((Path(evidence)/RELATIVE/'statistics-consumer-revision.json').read_text()) == value,
              'WORKLOAD_REVISION_RECEIPT')
    return value
