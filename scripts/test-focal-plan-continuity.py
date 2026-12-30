#!/usr/bin/env python3
"""Causal controls for immutable parent plans and explicit prepared successors."""
import argparse
import copy
import hashlib
import importlib.util
import json
from pathlib import Path


def run(helper):
    spec=importlib.util.spec_from_file_location('focal_plan_control', helper)
    module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
    commands=['cpulocal check', 'cpulocal preemption', 'cpulocal migration',
              'cpulocal check', 'lockdiag check', 'lockdiag stats']
    preparation=dict(commands=['cpulocal migration', *commands], new_boots=6,
        boots_per_profile=3, profiles=[['kvm',8],['tcg',4]],
        directory='local-boots-prepared',original_series_credit=0)
    positives=0;negative=[]
    for field in ('local_commands','positive_commands'):
        previous=dict(schema=1,build='same-frozen-runtime',ordinary_boots=39,
                      harness_inputs={'producer':'original'},**{field:commands.copy()})
        current=copy.deepcopy(previous);current['harness_inputs']={'consumer':'current'}
        def forbidden():raise AssertionError('Equal plans must not need preparation')
        module.verify(previous,current,field,commands,forbidden);positives+=1
        current[field]=preparation['commands'].copy()
        before=copy.deepcopy((previous,current,preparation));calls=[]
        def validate():calls.append(True);return preparation
        module.verify(previous,current,field,commands,validate)
        assert calls==[True] and (previous,current,preparation)==before
        positives+=1
        cases=(
            ('other-field','FOCAL_PLAN_NONCOMMAND_DRIFT',lambda p,c,d:c.update(ordinary_boots=38)),
            ('changed-source','FOCAL_PLAN_NONCOMMAND_DRIFT',lambda p,c,d:c.update(build='different')),
            ('missing-command-field','FOCAL_PLAN_NONCOMMAND_DRIFT',lambda p,c,d:c.pop(field)),
            ('extra-command','FOCAL_PLAN_COMMAND_DRIFT',lambda p,c,d:c[field].append('cpulocal check')),
            ('altered-prefix','FOCAL_PLAN_COMMAND_DRIFT',lambda p,c,d:c[field].__setitem__(0,'lockdiag check')),
            ('altered-original','FOCAL_PLAN_COMMAND_DRIFT',lambda p,c,d:p[field].__setitem__(0,'cpulocal migration')),
            ('missing-preparation','FOCAL_PLAN_PREPARATION_NOT_VALIDATED',lambda p,c,d:d.clear()),
            ('wrong-preparation-command','FOCAL_PLAN_PREPARATION_NOT_VALIDATED',lambda p,c,d:d['commands'].append('ps')),
            ('missing-boot','FOCAL_PLAN_PREPARATION_NOT_VALIDATED',lambda p,c,d:d.update(new_boots=5)),
            ('wrong-population','FOCAL_PLAN_PREPARATION_NOT_VALIDATED',lambda p,c,d:d.update(profiles=[['kvm',4],['tcg',4]])),
            ('history-credit','FOCAL_PLAN_PREPARATION_NOT_VALIDATED',lambda p,c,d:d.update(original_series_credit=1)),
            ('missing-proof','EXPECTED_PREPARATION_REJECTION',None))
        for name,reason,mutate in cases:
            p,c,d=copy.deepcopy(before)
            if mutate:mutate(p,c,d)
            def callback():
                if mutate is None:raise ValueError('EXPECTED_PREPARATION_REJECTION')
                return d
            try:module.verify(p,c,field,commands,callback)
            except ValueError as error:assert str(error)==reason,(field,name,str(error))
            else:raise AssertionError('Invalid prepared plan accepted: '+field+' '+name)
            negative.append(dict(field=field,name=name,reason=reason))
    return dict(status='PASS',positive=positives,negative_controls=negative,
        helper_sha256=hashlib.sha256(helper.read_bytes()).hexdigest(),
        test_sha256=hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
        new_guest_boots=0,scope='Actual shared predicate, both command fields, immutable inputs and mandatory validation callback. Real historical/successor guest predicates remain separately required.')


if __name__=='__main__':
    parser=argparse.ArgumentParser();parser.add_argument('--evidence',type=Path,required=True)
    args=parser.parse_args();args.evidence.mkdir(parents=True,exist_ok=False)
    value=run(Path(__file__).with_name('focal_plan_continuity.py'))
    (args.evidence/'result.json').write_text(json.dumps(value,indent=2,sort_keys=True)+'\n')
    print(json.dumps(dict(status=value['status'],positive=value['positive'],negative_controls=len(value['negative_controls']),new_guest_boots=0)))
