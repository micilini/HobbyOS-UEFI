#!/usr/bin/env python3
"""Exercise the packaging comparator with actual AST controls and typed drift."""
import copy
import hashlib
import importlib.util
import json
from pathlib import Path
import platform
from review_report import compare_reports, encoded, harness_proof


def run(witness=None):
    path=Path(__file__).with_name('test-workload-ast-format.py')
    spec=importlib.util.spec_from_file_location('aggregate_ast_controls',path)
    module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
    receipt=dict(schema=1,status='PASS',guest_boots=0,
        sources={path.name:hashlib.sha256(path.read_bytes()).hexdigest()},
        cases={'ast-format':module.run(),'consumer-boundaries':{'status':'PASS'},
               'readback':{'status':'PASS'},'panic-boundary':{'status':'PASS'}})
    proof=dict(schema=2,status='PASS',receipt_sha256=hashlib.sha256(encoded(receipt)).hexdigest(),
        recomputed=receipt,provenance=module.compare_harness_receipts(receipt,receipt))
    seed=dict(schema=1,status='READY_FOR_QEMU_REVIEW',candidate='a'*64,flags=['SELFTEST=1'],
        population=dict(boots=39,commands=1014),inherited=dict(obligations=[
            dict(obligation='unrelated',status='PASS',reason=None,proof={'parser':'must-stay'}),
            dict(obligation='task-state-harness-controls',status='PASS',reason=None,proof=proof)]))
    original=encoded(seed)
    exact=compare_reports(seed,seed)
    alternate=copy.deepcopy(seed);changed=harness_proof(alternate)
    modeled='3.13.5' if platform.python_version()!='3.13.5' else '3.12.3'
    changed['recomputed']['cases']['ast-format']['parser']=modeled
    changed['provenance']=module.compare_harness_receipts(receipt,changed['recomputed'])
    compatible=compare_reports(seed,alternate)
    assert exact['semantic_sha256']==compatible['semantic_sha256'] and encoded(seed)==original
    reordered=copy.deepcopy(seed)
    reordered['inherited']['obligations'].reverse()
    # Locate by name at either position, while list order itself remains semantic.
    compare_reports(reordered,reordered)
    rejected=[]

    def reject(name,mutate):
        value=copy.deepcopy(alternate);mutate(value)
        try:compare_reports(seed,value)
        except ValueError as error:rejected.append(dict(name=name,reason=str(error)))
        else:raise AssertionError('Accepted drift: '+name)

    reject('candidate',lambda r:r.update(candidate='b'*64))
    reject('flags',lambda r:r['flags'].append('SELFTEST=0'))
    reject('population',lambda r:r['population'].update(boots=38))
    reject('boolean-population',lambda r:r['population'].update(boots=True))
    reject('result',lambda r:r.update(status='FAIL'))
    reject('unknown-root',lambda r:r.update(unknown=True))
    reject('unknown-parser',lambda r:r['inherited']['obligations'][0]['proof'].update(parser='changed'))
    reject('receipt-identity',lambda r:harness_proof(r).update(receipt_sha256='0'*64))
    reject('source',lambda r:harness_proof(r)['recomputed']['sources'].update({path.name:'0'*64}))
    reject('ast',lambda r:harness_proof(r)['recomputed']['cases']['ast-format'].update(format='changed'))
    reject('unknown-proof',lambda r:harness_proof(r).update(extra=0))
    reject('unknown-provenance',lambda r:harness_proof(r)['provenance'].update(extra=0))
    reject('forged-version',lambda r:harness_proof(r)['provenance'].update(replay_parser='3.99.0'))
    reject('forged-change-flag',lambda r:harness_proof(r)['provenance'].update(parser_changed=False))
    reject('semantic-hash',lambda r:harness_proof(r)['provenance'].update(semantic_sha256='0'*64))
    reject('duplicate-obligation',lambda r:r['inherited']['obligations'].append(copy.deepcopy(r['inherited']['obligations'][1])))
    reject('missing-obligation',lambda r:r['inherited']['obligations'].pop())
    reject('order-changed',lambda r:r['inherited']['obligations'].reverse())
    provenance=dict(schema=1,status='PASS',positive=3,negative_controls=rejected,
        actual_parser=platform.python_version(),modeled_parser=modeled,
        second_interpreter_executed=False,exact=exact,compatible=compatible,guest_boots=0)
    if witness is not None:
        witness.update(provenance)
    # These are synthetic test reports. Their input hashes and actual/modeled
    # parser witnesses remain available separately; the repeatable control
    # receipt binds source bytes and both complete semantic comparisons.
    return dict(schema=1,status='PASS',positive=3,negative_controls=rejected,
        comparisons=dict(exact=exact['status'],allowed_parser_change=compatible['status'],
                         equal_semantics=exact['semantic_sha256']==compatible['semantic_sha256']),
        sources={path.name:hashlib.sha256(path.read_bytes()).hexdigest(),
                 'test-review-report.py':hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
                 'review_report.py':hashlib.sha256(path.with_name('review_report.py').read_bytes()).hexdigest()},
        second_interpreter_executed=False,guest_boots=0)


if __name__=='__main__':
    import argparse
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--witness',type=Path)
    args=parser.parse_args();witness={};value=run(witness)
    if args.witness:
        with args.witness.open('x') as stream:
            json.dump(witness,stream,sort_keys=True);stream.write('\n')
    print(json.dumps(value,sort_keys=True))
