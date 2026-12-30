"""Read retained C16 hosted executions independently of their PASS summaries."""
import importlib.util
import json
from pathlib import Path
import shlex
from numa_replay import sha
from numa_verify import require


def module(source, name):
    spec = importlib.util.spec_from_file_location(name.replace('-', '_'), source/'scripts'/(name+'.py'))
    value = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(value)
    return value


def inputs(source, producer, record):
    for name, digest in record.items():
        path = Path(name)
        if path.is_absolute():
            require(path.is_relative_to(producer), 'HOST_PRODUCER_PATH')
            path = path.relative_to(producer)
        require((source/path).resolve().is_relative_to(source) and sha(source/path)==digest,
                'HOST_SOURCE '+name)


def receipt(directory, name, code, *, suffixes=('stdout', 'stderr'), hashes=True):
    row = json.loads((directory/(name+'.json')).read_text())
    require(row['exit']==code, 'HOST_EXIT '+name)
    raw = [(directory/(name+'.'+suffix)).read_bytes() for suffix in suffixes]
    if hashes:
        for suffix, field in zip(suffixes, ('stdout', 'stderr')):
            require(sha(directory/(name+'.'+suffix))==row[field], 'HOST_RAW '+name)
    return row, *raw


def allocators(source, producer, directory, cache=False):
    native = module(source, 'per-cpu-allocator-host' if cache else 'test-numa-allocation-host')
    report = json.loads((directory/('results.json' if cache else 'result.json')).read_text())
    if not cache:
        inputs(source, producer, report['inputs'])
    rows = report['rows' if cache else 'cases']
    index = 4 if cache else 3
    cases = [(m, v, c) for m in native.MODES for v, c in
             [('original', c) for c in native.CASES]+[(r[0], r[index]) for r in native.MUTANTS]]
    require(len(rows)==len(cases)==report['executions'] and
            {(r['mode'], r['variant'], r['case']) for r in rows}==set(cases), 'HOST_ALLOC_POPULATION')
    for row in rows:
        mode, variant, case = row['mode'], row['variant'], row['case']
        folder = directory/mode/variant
        compiled, _, errors = receipt(folder, 'compile', 0)
        require(not errors and sha(folder/'test')==row['binary'], 'HOST_ALLOC_BINARY')
        mutant = next((m for m in native.MUTANTS if m[0]==variant), None)
        code = 41 if mutant else 17 if cache and case in ('owned', 'pending') else 0
        executed, out, err = receipt(folder, case, code)
        require(executed['argv']==[compiled['argv'][-1], case] and row['exit']==code,
                'HOST_ALLOC_COMMAND')
        expected = (b'', ('REFUSED '+mutant[index+1]+'\n').encode()) if mutant else \
                   (b'DETECTED live-embedded-lock\n', b'') if code==17 else \
                   (('PASS '+('' if cache else 'numa-allocation ')+case+'\n').encode(), b'')
        require((out, err)==expected, 'HOST_ALLOC_ORACLE')
        require('-Werror' in compiled['argv'] and
                ('-fsanitize=address' in compiled['argv'])==(mode=='asan') and
                ('-fsanitize=undefined' in compiled['argv'])==(mode=='ubsan'), 'HOST_ALLOC_MODE')
    return dict(status='PASS', executions=len(rows))


def discovery(source, producer, directory):
    report = json.loads((directory/'result.json').read_text())
    inputs(source, producer, report['inputs'])
    assertions = {
        'checksum':'p->source==NUMA_COMPATIBILITY && p->reason==reason && !p->storage && !f.live',
        'cpu-duplicate':'p->source==NUMA_COMPATIBILITY && p->reason==reason && !p->storage && !f.live',
        'overlap':'p->source==NUMA_COMPATIBILITY && p->reason==reason && !p->storage && !f.live',
        'cleanup':'!f.live',
        'disabled':'p->source==NUMA_SRAT && p->reason==0 && p->node_count==2 && p->range_count==3',
        'distance':'p.distance_source==NUMA_DISTANCE_DEFAULT && p.distance_reason==reason',
        'firmware-domain':'numa_plan_distance(&p,0,1,&d)&&d==21',
        'mandatory-input':'!numa_plan_build(&p,&in,srat,srat_size,1,slit,slit_size,1)',
    }
    expected = {f'{subject}-{mode}' for mode in ('normal', 'ubsan', 'asan') for subject in
                ('planner', 'pmm', 'pmm-allocation-regression', 'boot', 'acpi')} | \
               {'mutant-'+name for name in assertions}
    rows = report['cases']
    require(len(rows)==len(expected) and {r['name'] for r in rows}==expected, 'HOST_DISCOVERY_POPULATION')
    for row in rows:
        name = row['name']; mutant = name.startswith('mutant-')
        require(row['compiling_mutant']==mutant, 'HOST_DISCOVERY_VARIANT')
        compiled, _, errors = receipt(directory, name+'-build', 0)
        executed, out, err = receipt(directory, name+'-run', -6 if mutant else 0)
        require(not errors and executed['argv']==[compiled['argv'][-1]], 'HOST_DISCOVERY_COMMAND')
        if mutant:
            require(('Assertion `'+assertions[name[7:]]+"' failed.").encode() in err,
                    'HOST_DISCOVERY_CAUSE')
        else:
            require(b'PASS' in out and not err, 'HOST_DISCOVERY_ORACLE')
    return dict(status='PASS', executions=len(rows))


def rcu(source, producer, directory):
    native = module(source, 'rcu-host')
    plan = json.loads((directory/'plan.json').read_text())
    inputs(source, producer, plan['inputs'])
    require(plan['suites']==native.SUITES and plan['roles']==native.MODES and
            plan['mutations']==json.loads(json.dumps(native.MUTANTS)) and plan['timeout']==30, 'HOST_RCU_PLAN')
    rows = json.loads((directory/'attempts.json').read_text())
    by_name = {r['name']:r for r in rows}; expected = set(); executions = 0
    for suite, cases in native.SUITES.items():
        for mode in native.MODES:
            for mutant in [None, *[m for m in native.MUTANTS if m[4] in cases]]:
                label = suite+'-'+mode+('-'+mutant[0] if mutant else '')
                build = by_name[label+'-build']; expected.add(label+'-build')
                require(build['code']==0 and build['argv'][0]=='gcc' and
                        not (directory/(label+'-build.err')).read_bytes() and
                        not (directory/(label+'-build.out')).read_bytes(), 'HOST_RCU_BUILD')
                for case in [mutant[4]] if mutant else cases:
                    name = label if mutant else label+'-'+case
                    expected.add(name); row = by_name[name]
                    require(row['argv']==[build['argv'][-1], case] and row['code']==(19 if mutant else 0) and
                            sha(directory/label)==row['binary'], 'HOST_RCU_EXECUTION')
                    out = (directory/(name+'.out')).read_bytes(); err = (directory/(name+'.err')).read_bytes()
                    oracle = (b'', ('REJECT '+mutant[5]+'\n').encode()) if mutant else \
                             (('RCU PASS '+case+'\n').encode(), b'')
                    require((out, err)==oracle, 'HOST_RCU_CAUSE'); executions += 1
    require(len(rows)==len(by_name)==len(expected) and set(by_name)==expected, 'HOST_RCU_POPULATION')
    return dict(status='PASS', executions=executions)


def capacity(directory):
    cases = 'bootstrap boundary capacity-32 capacity-65 capacity-2048 deferred efi irq-storage lock pmm preparation recorder-plan recorder-standalone runtime tlb'.split()
    expected = {case+'-'+mode for case in cases for mode in ('normal', 'ubsan', 'asan')}
    require({p.stem for p in directory.glob('*.log')}==expected, 'HOST_CAPACITY_POPULATION')
    for name in expected:
        lines = (directory/(name+'.log')).read_text().splitlines()
        command = shlex.split(lines[0]); mode = name.rsplit('-', 1)[1]
        require(command[0]=='gcc' and Path(command[-1]).name==name and (directory/name).is_file() and
                '-Werror' in command and ('-fsanitize=address' in command)==(mode=='asan') and
                ('-fsanitize=undefined' in command)==(mode=='ubsan'), 'HOST_CAPACITY_BUILD')
        text = '\n'.join(lines[1:])
        require('PASS' in text and not any(x in text for x in ('runtime error:', 'ERROR: AddressSanitizer',
                'ERROR: LeakSanitizer', "failed.", 'FAIL')), 'HOST_CAPACITY_ORACLE')
        if name.startswith('capacity-'):
            require('slots='+name.split('-')[1]+' ' in text, 'HOST_CAPACITY_WIDTH')
    return dict(status='PASS', executions=len(expected), individual_exit_receipts=False,
                exit_authority='Full shell aggregate records and fresh full execution')


def graph(source, producer, directory):
    report=json.loads((directory/'result.json').read_text())
    inputs(source,producer,report['inputs'])
    require(report['status']=='PASS_ACTUAL_C' and report['executions']==3 and
            report['cases_per_execution']==47 and report['exhaustive_graphs_per_execution']==4096,
            'HOST_GRAPH_RESULT')
    script=module(source,'lock-graph-tests')
    rows=json.loads((directory/'commands.json').read_text())
    names=['normal','ubsan','asan',*script.MUTANTS]
    require(rows==report['commands'] and [r['name'] for r in rows]==
            [name+'-'+kind for name in names for kind in ('compile','execute')],'HOST_GRAPH_COMMANDS')
    require([r['name'] for r in report['mutants']]==list(script.MUTANTS),'HOST_GRAPH_MUTANTS')
    original=(source/'kernel/src/core/lock_graph.c').read_text()
    for entry in report['mutants']:
        name=entry['name'];old,new,reason=script.MUTANTS[name];path=directory/(name+'.c')
        require(original.count(old)==1 and path.read_text()==original.replace(old,new) and
                sha(path)==entry['sha256'] and entry['reason']==reason and path.name==entry['source'],
                'HOST_GRAPH_MUTATION '+name)
    for i,name in enumerate(names):
        build,run=rows[2*i:2*i+2]
        for r in (build,run):
            require(r['log']==r['name']+'.log' and sha(directory/r['log'])==r['sha256'],'HOST_GRAPH_RAW')
        require(build['exit']==0 and Path(build['argv'][-1]).name==name and
                run['argv']==[build['argv'][-1]] and (directory/name).is_file(),'HOST_GRAPH_BUILD')
        output=(directory/run['log']).read_text()
        if name in script.MUTANTS:
            require(run['exit']==1 and output.startswith('REJECT '+script.MUTANTS[name][2]+' line='),
                    'HOST_GRAPH_CAUSE '+name)
        else:
            require(run['exit']==0 and output==
                    'PASS actual-C cases=47 exhaustive_graphs=4096 concurrent_threads=8 acquisitions=8000\n',
                    'HOST_GRAPH_POSITIVE '+name)
    return dict(status='PASS',executions=3,mutants=len(report['mutants']),cases_per_execution=47)


def tlb_capacity(source, producer, directory):
    report = json.loads((directory/'result.json').read_text()); inputs(source, producer, report['inputs'])
    rows = json.loads((directory/'commands.json').read_text())
    require(report['commands']==rows, 'HOST_TLB_COMMANDS')
    lookup = {r['name']:r for r in rows}; expected = set(); executions = 0
    causes = {'truncate-32':'seen==g_cpu_count', 'omit-last':'seen==g_cpu_count',
              'merge-value':'value==s->value', 'merge-cr3':'value==s->value',
              'merge-loads':'value==s->value','merge-success':'value==s->value','infer-apic':'apic==s->apic',
              'ignore-full-counts':'!emit_operation(0,0,0,&interval)',
              'ignore-population':'!emit_operation(0,0,0,&interval)'}
    for mode in ('normal', 'ubsan', 'asan'):
        for mutant in [None, *causes]:
            label = mode+('-'+mutant if mutant else ''); build = lookup[label+'-build']
            expected.add(label+'-build')
            require(build['exit']==0 and build['argv'][0]=='gcc', 'HOST_TLB_BUILD')
            for n in [129] if mutant else [1, 33, 65, 129, 2048]:
                name = label+'-'+str(n); expected.add(name); row = lookup[name]
                require(row['argv']==[build['argv'][-1], str(n)] and row['exit']==(-6 if mutant else 0),
                        'HOST_TLB_EXIT')
                stderr = (directory/(name+'.err')).read_text()
                marker = causes[mutant] if mutant else \
                         f'TLB_CAPACITY_HOST PASS cpus={n} negative_counts=6 privileged=SUBSTITUTED'
                require(marker in stderr, 'HOST_TLB_CAUSE'); executions += 1
    require(len(rows)==len(lookup)==len(expected) and set(lookup)==expected and report['positives']==15 and
            report['mutants']==3*len(causes) and report['count_refusals']==90, 'HOST_TLB_POPULATION')
    for row in rows:
        require(sha(directory/(row['name']+'.out'))==row['stdout'] and
                sha(directory/(row['name']+'.err'))==row['stderr'], 'HOST_TLB_BYTES')
    return dict(status='PASS', executions=executions, count_refusals=90)


def stack(source, producer, directory):
    import per_cpu_evidence as V
    report = json.loads((directory/'result.json').read_text()); inputs(source, producer, report['inputs'])
    current, proof = V.module('stack-guard-host').paging_source()
    require(report['paging_source']==proof and (directory/'stack-paging-extracted.h').read_text()==current,
            'HOST_STACK_EXTRACTION')
    require([r['mode'] for r in report['cases']]==['normal','ubsan','asan'], 'HOST_STACK_POPULATION')
    for row in report['cases']:
        mode = row['mode']; compiled, _, err = receipt(directory, mode+'-compile', 0)
        executed, out, errors = receipt(directory, mode+'-execute', 0)
        require(not err and not errors and sha(directory/mode)==row['binary_sha256'] and
                executed['argv']==[compiled['argv'][-1]] and
                out==b'NUMA_STACK_HOST PASS actual_stack_mapper=1 nodes=2 retirement=2 rollback=1 boundary=HOSTED\n',
                'HOST_STACK_ORACLE')
    return dict(status='PASS', executions=3)


def serial(source, producer, directory):
    from serial_session import Decoder, MAX_OUTPUT, boot_hello, crc, digest
    from serial_topology import verify_topology
    inputs(source, producer, json.loads((directory/'inputs.json').read_text()))
    rows = json.loads((directory/'topology.json').read_text())
    expected = {(mode, shape, size) for mode in ('normal', 'ubsan', 'asan') for shape, sizes in
                [('sparse', [4,24,32]), ('dense', [4,24,32]), ('limit', [MAX_OUTPUT-1,MAX_OUTPUT,MAX_OUTPUT+1])]
                for size in sizes}
    require(len(rows)==len(expected) and {(r['mode'],r['case'],r['size']) for r in rows}==expected,
            'HOST_SERIAL_POPULATION')
    for mode in ('normal','ubsan','asan'):
        compiled, _, errors = receipt(directory, mode+'-compile', 0, suffixes=('out','err'), hashes=False)
        executed, out, err = receipt(directory, mode+'-execute', 0, suffixes=('out','err'), hashes=False)
        require(not errors and not err and b'PASS calls=' in out and
                executed['argv']==[compiled['argv'][-1]], 'HOST_SERIAL_EXECUTION')
        for scenario, label in enumerate(('waiter','permit','failed')):
            row, wire, errors = receipt(directory, mode+'-boot-'+label, 0, suffixes=('bin','err'))
            require(not errors and wire[:4101]==b'L'*4101 and
                    row['argv']==[compiled['argv'][-1], 'boot', str(scenario)], 'HOST_SERIAL_BOOT')
            if label=='failed':
                require(wire[4101:]==b'\r\n[SERIAL] disabled reason=BOOT\r\n', 'HOST_SERIAL_BOOT_REFUSAL')
            else:
                hello = boot_hello(wire)
                require(hello['port']=='02f8' and hello['session']=='0000000000001234' and hello['next']==1 and
                        wire.count(b'hobby> ')==1 and wire.endswith(b'hobby> '), 'HOST_SERIAL_BOOT_HELLO')
    def decode(command, sequence, wire, loss=False):
        parser = Decoder({'command':command}, dict(session='0000000000001234', next=sequence),
                         '0123456789abcdef0123456789abcdef')
        try:
            for i in range(0,len(wire),4093): parser.feed(wire[i:i+4093])
            result = parser.result()
            require(not loss and result['handler']==0 and result['response']['completed']==sequence and
                    result['response']['crc']==crc(parser.data), 'HOST_SERIAL_RESPONSE')
        except ValueError as exc:
            require(loss and str(exc)=='OUTPUT_LOSS' and parser.rc==0, 'HOST_SERIAL_LOSS')
        require(parser.blocks==(len(parser.data)+127)//128, 'HOST_SERIAL_BLOCKS')
        return bytes(parser.data)
    for item in rows:
        mode, shape, size = item['mode'], item['case'], item['size']
        label = f'{mode}-{shape}-{size}'
        row, wire, reference = receipt(directory, label, 0, suffixes=('wire','reference'))
        require(row['argv'][-2:]==[shape,str(size)] and item['wire_bytes']==len(wire) and
                item['sha256']==digest(wire), 'HOST_SERIAL_WIRE')
        if shape=='limit':
            data = decode('ps',1,wire,size>MAX_OUTPUT)
            require(data==b'\n'+b'x'*(min(size,MAX_OUTPUT)-1), 'HOST_SERIAL_LIMIT')
            if size>MAX_OUTPUT:
                require(b'one real handler' in decode('mem',2,reference), 'HOST_SERIAL_RECOVERY')
            else: require(not reference, 'HOST_SERIAL_EXTRA')
        else:
            data = decode('cpu topology',1,wire)
            require(data==reference and verify_topology(data,size,wire)==item['rows'], 'HOST_SERIAL_TOPOLOGY')
        require(len(data)==item['data_bytes'] and crc(data)==item['crc'] and digest(data)==item['output_sha256'],
                'HOST_SERIAL_PAYLOAD')
    return dict(status='PASS', executions=39, complete_transport_captures=27)


def serial_proof(source, producer, directory):
    report = json.loads((directory/'receipt.json').read_text())
    inputs(source, producer, report['source_sha256'])
    subjects = ('serial','record','command','summary','boot-publication','tlb-proof','tlb-emitter','tlb-uart-export')
    expected = {(subject,mode) for subject in subjects for mode in ('normal','ubsan','asan')}
    rows = report['executions']
    require(len(rows)==len(expected) and {(r['subject'],r['mode']) for r in rows}==expected,
            'HOST_SERIAL_PROOF_POPULATION')
    for row in rows:
        name = row['subject']+'-'+row['mode']
        require(sha(directory/name)==row['sha256'], 'HOST_SERIAL_PROOF_BINARY')
        for phase, argv in zip(('compile','execute'), row['commands']):
            label = name+'-'+phase; recorded = json.loads((directory/(label+'.json')).read_text())
            log = directory/(label+'.log')
            require(recorded['exit']==0 and recorded['argv']==argv and sha(log)==recorded['output_sha256'],
                    'HOST_SERIAL_PROOF_EXECUTION')
            if phase=='execute': require('PASS' in log.read_text(), 'HOST_SERIAL_PROOF_ORACLE')
    return dict(status='PASS', executions=len(rows))


def serial_control(source, producer, directory):
    inputs(source, producer, json.loads((directory/'inputs.json').read_text()))
    expected = set(); executions = 0
    for mode in ('normal','ubsan','asan'):
        build, _, errors = receipt(directory, mode+'-compile', 0, suffixes=('out','err'), hashes=False)
        expected.add(mode+'-compile'); require(not errors, 'HOST_CONTROL_BUILD')
        for label, args in [(str(case),[str(case)]) for case in range(8)]+[
                (case,['0',case]) for case in ('handler-failed','tx-yield','tx-busy','tx-last','tx-absent')]:
            if label=='handler-failed': args=['0','failed']
            name = mode+'-'+label; expected.add(name)
            row, out, err = receipt(directory,name,0,suffixes=('out','err'),hashes=False)
            require(row['argv']==[build['argv'][-1],*args] and not err and out.startswith(b'PASS '),
                    'HOST_CONTROL_POSITIVE'); executions += 1
    for label in ('on-cpu','wait-object','generation','wake-intent','active','blocked','exiting','no-proof-yield'):
        name = 'mutant-'+label
        build, _, errors = receipt(directory,name+'-compile',0,suffixes=('out','err'),hashes=False)
        expected.add(name+'-compile'); expected.add(name+'-execute')
        row, _, err = receipt(directory,name+'-execute',-6,suffixes=('out','err'),hashes=False)
        require(not errors and row['argv'][0]==build['argv'][-1] and b'Assertion' in err and b'failed.' in err,
                'HOST_CONTROL_CAUSAL_ASSERTION'); executions += 1
    files = {p.stem for p in directory.glob('*.json')} - {'inputs','receipt'}
    require(files==expected, 'HOST_CONTROL_POPULATION')
    return dict(status='PASS', executions=executions, positive_executions=39, mutants=8)
