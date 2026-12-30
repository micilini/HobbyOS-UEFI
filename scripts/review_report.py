"""Closed aggregate comparison for the already permitted parser provenance."""
import copy
import hashlib
import importlib.util
import json
from pathlib import Path

OBLIGATION='task-state-harness-controls'
POLICY='task-state-harness-parser-provenance-v1'


def encoded(value):
    return json.dumps(value,sort_keys=True,separators=(',',':'),allow_nan=False).encode()


def require(condition,reason):
    if not condition:
        raise ValueError('REVIEW_REPORT_'+reason)


def harness_proof(report):
    found=[]
    node=report
    while type(node) is dict:
        rows=node.get('obligations',[])
        require(type(rows) is list,'OBLIGATIONS_SCHEMA')
        for row in rows:
            require(type(row) is dict,'OBLIGATION_SCHEMA')
            if row.get('obligation')==OBLIGATION:
                require(set(row)=={'obligation','status','reason','proof'} and
                        row['status']=='PASS' and row['reason'] is None,'HARNESS_ROW')
                found.append(row['proof'])
        node=node.get('inherited')
    require(len(found)==1,'HARNESS_POPULATION')
    return found[0]


def compare_reports(collected,replayed):
    """Keep every semantic field and every unrecognized field invariant.

    The report must contain exactly one named schema-2 harness obligation.
    Each proof is checked against the producer's schema-1 receipt comparator,
    including its semantic hash and actual recorded parser versions. Only
    the three documented replay-environment fields are normalized on copies.
    This compares results; it does not execute or approve their populations.
    """
    require(type(collected) is dict and type(replayed) is dict,'ROOT_SCHEMA')
    path=Path(__file__).with_name('test-workload-ast-format.py')
    spec=importlib.util.spec_from_file_location('report_ast_provenance',path)
    module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
    left,right=copy.deepcopy(collected),copy.deepcopy(replayed)
    proofs=[harness_proof(left),harness_proof(right)]
    environments=[]
    for proof in proofs:
        require(type(proof) is dict and set(proof)==
                {'schema','status','receipt_sha256','recomputed','provenance'} and
                type(proof['schema']) is int and proof['schema']==2 and
                proof['status']=='PASS','HARNESS_PROOF_SCHEMA')
        provenance=proof['provenance']
        require(type(provenance) is dict and set(provenance)==
                {'schema','policy','collection_parser','replay_parser','parser_changed',
                 'semantic_sha256','normalized_fields'},'PROVENANCE_SCHEMA')
        receipt=proof['recomputed']
        historical=copy.deepcopy(receipt)
        try:
            historical['cases']['ast-format']['parser']=provenance['collection_parser']
            expected=module.compare_harness_receipts(historical,receipt)
        except (KeyError,TypeError) as error:
            raise ValueError('REVIEW_REPORT_RECEIPT_SCHEMA') from error
        require(encoded(expected)==encoded(provenance),'PROVENANCE_INCONSISTENT')
        require(provenance['policy']==POLICY,'PROVENANCE_POLICY')
        require(type(proof['receipt_sha256']) is str and len(proof['receipt_sha256'])==64 and
                all(c in '0123456789abcdef' for c in proof['receipt_sha256']),'RECEIPT_HASH')
        environments.append(copy.deepcopy(provenance))
    # The native comparator independently enforces the receipt's closed schema
    # and every source, projection, result and population inside it.
    module.compare_harness_receipts(proofs[0]['recomputed'],proofs[1]['recomputed'])
    for proof in proofs:
        del proof['provenance']['replay_parser']
        del proof['provenance']['parser_changed']
        del proof['recomputed']['cases']['ast-format']['parser']
    require(encoded(left)==encoded(right),'SEMANTIC_DRIFT')
    return dict(schema=1,status='PASS_REPORT_EQUIVALENCE',policy=POLICY,
                obligation=OBLIGATION,semantic_sha256=hashlib.sha256(encoded(left)).hexdigest(),
                collected_sha256=hashlib.sha256(encoded(collected)).hexdigest(),
                replayed_sha256=hashlib.sha256(encoded(replayed)).hexdigest(),
                environments=environments,
                normalized_fields=['proof.provenance.parser_changed',
                    'proof.provenance.replay_parser','proof.recomputed.cases.ast-format.parser'],
                guest_boots=0,maintainer_approval=False)
