#!/usr/bin/env python3
"""Synthetic transport controls; no captured boot or accepted file is modified."""
import argparse
import copy
import json
import os
from pathlib import Path
import shutil
import tempfile
import stat
import struct
import zipfile
import zlib
import memory_evidence as E
import review_transport as R

REQUIRED={'traversal','duplicate-destination','conflicting-reference','unlisted-object','missing-object',
          'hash-substitution','logical-expansion','chunk-expansion','unknown-type','wrong-mode',
          'unconsumed-object','source-substitution','inside-extraction','existing-scratch','ancestor-symlink',
          'compressed-expansion','compressed-codec','whole-history-selection','unbound-dependency',
          'archive-expansion','archive-mode','scratch-exhaustion','privileged-input-mode',
          'group-mode-outside-source','source-mode-substitution','world-writable-source',
          'history-wrong-role','history-nested-script','history-binary',
          'history-mode-substitution','history-privileged','history-world-writable'}
LEGACY_REQUIRED=REQUIRED-{'history-wrong-role','history-nested-script','history-binary',
                          'history-mode-substitution','history-privileged','history-world-writable'}

def run(output):
    output=Path(output);output.mkdir(parents=True,exist_ok=False);cases=[]
    E.require(not R.local_binary_only('.img',b'fake',13,True) and
              not R.local_binary_only('.elf',b'\x7fELF',65536,True) and
              R.local_binary_only('.img',b'fake',13,False) and
              R.local_binary_only('.img',b'boot',67108864,True),
              'native fixture stand-in/full binary selection boundary')
    with tempfile.TemporaryDirectory(prefix='review-transport-controls-') as temporary:
        root=Path(temporary);package=root/'package';(package/'source').mkdir(parents=True)
        source=package/'source/input.txt';source.write_text('Source remains directly readable.\n')
        E.write(package/'source-manifest.json',{'files':[{'path':'input.txt','size':source.stat().st_size,'sha256':E.sha(source),'mode':'100644'}]})
        original=root/'capture.log';original.write_bytes(b'Exact original framed bytes\n'*50000)
        second=root/'cumulative.log';second.write_bytes(original.read_bytes()+b'next receipt\n')
        store=R.Store(package)
        store.add(original,'evidence/original.log','current-raw',['byte-replay'])
        store.add(original,'evidence/alias.log','current-raw',['byte-replay'])
        store.add(second,'evidence/cumulative.log','current-raw',['byte-replay'])
        store.add(source,'baseline-source/input.txt','prior-source',['source-tree'])
        private_inputs=[]
        for permissions in (0o444,0o640,0o700):
            private=root/('private-'+oct(permissions));private.write_text('Literal mode '+oct(permissions)+'\n')
            os.chmod(private,permissions)
            name='evidence/'+private.name
            store.add(private,name,'private-native-input',['mode-replay'])
            private_inputs.append((private,name,permissions))
        for permissions in (0o664,0o775):
            captured=root/('captured-source-'+oct(permissions))
            captured.write_text('Literal native source mode '+oct(permissions)+'\n')
            os.chmod(captured,permissions)
            name='evidence/current-campaign/regression-attempts/native/evidence/source/'+captured.name
            store.add(captured,name,'native-source-snapshot',['mode-replay'])
            private_inputs.append((captured,name,permissions))
        for role in ('installed-consumer-history','installed-lock-progress-consumers'):
            for permissions,suffix in ((0o664,'.py'),(0o775,'.sh')):
                captured=root/(role+suffix)
                captured.write_text(role+' literal historical consumer mode '+oct(permissions)+'\n')
                os.chmod(captured,permissions)
                name='preservation/planning/'+role+'/scripts/consumer'+suffix
                store.add(captured,name,'historical-consumer-source',['mode-replay'])
                private_inputs.append((captured,name,permissions))
        store.finish([]);pristine=json.loads((package/'transport-manifest.json').read_text())
        R.materialize(package,root/'restored')
        E.require((root/'restored/evidence/original.log').read_bytes()==original.read_bytes() and
                  (root/'restored/evidence/cumulative.log').read_bytes()==second.read_bytes(),
                  'positive lossless byte reconstruction failed')
        for private,name,permissions in private_inputs:
            restored=root/'restored'/name
            E.require(restored.read_bytes()==private.read_bytes() and
                      stat.S_IMODE(restored.stat().st_mode)==permissions,
                      'private native input permissions changed')
        def manifest(value):
            (package/'transport-manifest.json').write_bytes(E.canonical(value))
            (package/'content-selection.json').write_bytes(E.canonical({'schema':2,'manifest':'transport-manifest.json',
                'sha256':E.sha(package/'transport-manifest.json')}))
        def reject(name,reason,action):
            try:action()
            except (ValueError,OSError) as error:
                actual=str(error);E.require(reason in actual,'transport rejection boundary: '+name+': '+actual)
            else:raise ValueError('transport negative accepted: '+name)
            cases.append({'name':name,'synthetic':True,'expected_boundary':reason,'actual_reason':actual.replace(str(root),'<SCRATCH>'),
                          'exit_status':1})
        selected=copy.deepcopy(pristine)
        privileged=root/'privileged-input';privileged.write_text('Rejected mode\n');os.chmod(privileged,0o4755)
        reject('privileged-input-mode','transport input mode',lambda:store.add(
            privileged,'evidence/privileged','invalid-permissions',['negative']))
        group_source=root/'captured-source-0o664'
        reject('group-mode-outside-source','transport input mode',lambda:store.add(
            group_source,'evidence/unclassified-source','invalid-permissions',['negative']))
        world_source=root/'world-source';world_source.write_text('Rejected source mode\n')
        os.chmod(world_source,0o666)
        reject('world-writable-source','transport input mode',lambda:store.add(
            world_source,'evidence/current-campaign/regression-attempts/native/evidence/source/world.c',
            'native-source-snapshot',['negative']))
        changed_mode=copy.deepcopy(pristine)
        mode_row=next(r for r in changed_mode['raw'] if r['os_permissions']==0o775)
        mode_row['os_permissions']=0o664
        manifest(changed_mode)
        reject('source-mode-substitution','transport mode/size limit',lambda:R.validate(package))
        manifest(pristine)
        history_prefix='preservation/planning/installed-consumer-history/scripts/'
        for name,destination in (
            ('history-wrong-role','preservation/planning/unclassified/scripts/consumer.py'),
            ('history-nested-script',history_prefix+'nested/consumer.py'),
            ('history-binary',history_prefix+'kernel.elf')):
            reject(name,'transport input mode',lambda destination=destination:store.add(
                group_source,destination,'invalid-history-role',['negative']))
        for name,rejected_input in (('history-privileged',privileged),
                                    ('history-world-writable',world_source)):
            reject(name,'transport input mode',lambda rejected_input=rejected_input:store.add(
                rejected_input,history_prefix+'consumer.py','invalid-history-mode',['negative']))
        changed_mode=copy.deepcopy(pristine)
        mode_row=next(r for r in changed_mode['raw'] if r['path']==history_prefix+'consumer.sh')
        mode_row['os_permissions']=0o664
        manifest(changed_mode)
        reject('history-mode-substitution','transport mode/size limit',lambda:R.validate(package))
        manifest(pristine)
        for row in selected['raw']:
            if row['path'].startswith('evidence/') and not row['path'].startswith('evidence/current-campaign/'):
                row['path']=row['path'].replace('evidence/','evidence/current-campaign/',1)
        R.selection_audit(selected)
        historical=copy.deepcopy(selected);historical['raw'][0]['path']='evidence/retired/entire-campaign/capture.log'
        reject('whole-history-selection','unapproved review selection root',lambda:R.selection_audit(historical))
        unbound=copy.deepcopy(selected);unbound['raw'][0]['consumers']=['receipt:missing.json']
        reject('unbound-dependency','no consuming receipt',lambda:R.selection_audit(unbound))
        for name,reason,change in [
            ('traversal','unsafe evidence path',lambda v:v['raw'][0].update(path='../escape')),
            ('duplicate-destination','duplicate transport destination',lambda v:v['raw'].append(copy.deepcopy(v['raw'][0]))),
            ('conflicting-reference','conflicting reconstruction destination',lambda v:v['raw'][1].update(blob=v['raw'][0]['path'],sha256='0'*64)),
            ('hash-substitution','transport reconstructed hash',lambda v:v['raw'][1].update(sha256='0'*64)),
            ('logical-expansion','transport mode/size limit',lambda v:v['raw'][1].update(size=R.MAX_FILE+1)),
            ('chunk-expansion','transport chunk expansion limit',lambda v:v['raw'][1]['chunks'][0].update(size=R.CHUNK+1)),
            ('unconsumed-object','transport unused selection',lambda v:v['raw'][0].update(consumers=[])),
            ('wrong-mode','transport mode/size limit',lambda v:v['raw'][0].update(os_permissions=0o664)),
            ('compressed-codec','compressed object bounds/codec',lambda v:v['blobs'][0].update(codec='unrecognized')),
        ]:
            value=copy.deepcopy(pristine);change(value);manifest(value)
            reject(name,reason,lambda:R.validate(package));manifest(pristine)
        extra=package/'objects'/('0'*64);extra.write_text('unlisted')
        reject('unlisted-object','unexpected transport object',lambda:R.validate(package));extra.unlink()
        blob=package/pristine['blobs'][0]['path'];saved=blob.read_bytes();blob.unlink()
        reject('missing-object','No such file',lambda:R.validate(package));blob.write_bytes(saved);os.chmod(blob,0o644)
        blob.unlink();blob.symlink_to(source)
        reject('unknown-type','transport nonregular object type',lambda:R.validate(package));blob.unlink();blob.write_bytes(saved);os.chmod(blob,0o644)
        malicious=zlib.compress(b'x'*(R.CHUNK*2));blob.write_bytes(malicious)
        expanded=copy.deepcopy(pristine);expanded['blobs'][0].update(stored_size=len(malicious),stored_sha256=R.digest_bytes(malicious))
        manifest(expanded)
        reject('compressed-expansion','compressed object expansion/termination',lambda:R.validate(package))
        blob.write_bytes(saved);manifest(pristine)
        before=source.read_bytes();source.write_bytes(b'bad')
        reject('source-substitution','transport chunk hash/size substitution',lambda:R.validate(package));source.write_bytes(before)
        reject('inside-extraction','external scratch',lambda:R.materialize(package,package/'scratch'))
        reject('existing-scratch','external scratch',lambda:R.materialize(package,root/'restored'))
        (root/'alias').symlink_to(root/'restored',target_is_directory=True)
        reject('ancestor-symlink','scratch ancestor symlink',lambda:R.materialize(package,root/'alias/new'))
        usage=R.shutil.disk_usage
        try:
            R.shutil.disk_usage=lambda p:shutil._ntuple_diskusage(1,1,0)
            reject('scratch-exhaustion','insufficient reconstruction scratch space',lambda:R.materialize(package,root/'too-large'))
        finally:R.shutil.disk_usage=usage
        compressed=root/'controlled.zip'
        info=zipfile.ZipInfo('manifest.json');info.create_system=3;info.external_attr=(stat.S_IFREG|0o644)<<16
        with zipfile.ZipFile(compressed,'x') as archive:archive.writestr(info,b'{}\n')
        R.archive_admission(compressed,root/'extract')
        clean=compressed.read_bytes();central=clean.index(b'PK\x01\x02')
        mutated=bytearray(clean);struct.pack_into('<I',mutated,central+24,R.MAX_FILE+1);compressed.write_bytes(mutated)
        reject('archive-expansion','archive file expansion limit',lambda:R.archive_admission(compressed,root/'extract'))
        mutated=bytearray(clean);struct.pack_into('<I',mutated,central+38,(stat.S_IFREG|0o664)<<16);compressed.write_bytes(mutated)
        reject('archive-mode','archive exact mode/type',lambda:R.archive_admission(compressed,root/'extract'))
        compressed.write_bytes(clean)
        R.validate(package)
        report=R.size_report(package)
        E.require(report['exact_whole_file_duplicate_savings']==original.stat().st_size and
                  report['total_content_savings']>report['exact_whole_file_duplicate_savings'],
                  'prefix and exact deduplication positive control')
        E.require(sum(g['attributed_stored_chunk_bytes'] for g in report['purpose_groups'].values())==
                  sum(p.stat().st_size for p in (package/'objects').iterdir()),
                  'stored group attribution duplicates or omits bytes')
    value={'schema':2,'status':'PASS','positive':['exact-bytes','current-source-direct','whole-file-dedup','prefix-chunks','immutable-originals',
           'small-synthetic-payload-retained','full-vm-image-local','nonoverlapping-size-attribution',
           'literal-private-input-modes','literal-native-source-modes',
           'literal-historical-consumer-source-modes'],
           'cases':cases}
    legacy=copy.deepcopy(value);legacy['schema']=1
    legacy['cases']=[row for row in legacy['cases'] if row['name'] in LEGACY_REQUIRED]
    legacy['positive'].remove('literal-historical-consumer-source-modes')
    verify(legacy)
    verify(value);E.write(output/'results.json',value);return value

def verify(value):
    # Historical reports retain the original population. New source-mode
    # controls require their own schema and do not relabel old executions.
    required={1:LEGACY_REQUIRED,2:REQUIRED}.get(value.get('schema'))
    E.require(required is not None and value['status']=='PASS' and
              len(value['cases'])==len(required) and
              {r['name'] for r in value['cases']}==required,'transport fixture coverage')
    for row in value['cases']:
        E.require(row['synthetic'] and row['exit_status']==1 and row['expected_boundary'] in row['actual_reason'],
                  'transport fixture wrong boundary')



def compiler_source_modes():
    """Exercise literal modes for the four retained compiler-failure sources."""
    paths={
        'kernel/src/memory/image_walk.c':0o664,
        'kernel/src/memory/image_walk.h':0o664,
        'scripts/memory-current-regression.py':0o664,
        'scripts/test-panic-lock-contention.sh':0o775,
    }
    prefix='preservation/panic-production-ice-original/'
    negatives=[]
    with tempfile.TemporaryDirectory(prefix='compiler-source-mode-controls-') as temporary:
        root=Path(temporary);package=root/'package';(package/'source').mkdir(parents=True)
        current=package/'source/input.txt';current.write_text('Direct source.\n')
        E.write(package/'source-manifest.json',{'files':[{'path':'input.txt',
            'size':current.stat().st_size,'sha256':E.sha(current),'mode':'100644'}]})
        store=R.Store(package);inputs=[]
        for index,(name,mode) in enumerate(paths.items()):
            source=root/('source-'+str(index));source.write_text('Retained source fixture '+name+'\n')
            os.chmod(source,mode);store.add(source,prefix+name,'compiler-source-fixture',['literal-mode-replay'])
            inputs.append((source,prefix+name,mode))
        cases=[('unknown-script',0o775,prefix+'scripts/unknown.sh'),
            ('unknown-core-source',0o664,prefix+'kernel/src/memory/unknown.c'),
            ('nested-script',0o664,prefix+'scripts/nested/memory-current-regression.py'),
            ('other-history-role',0o664,'preservation/other-history/scripts/memory-current-regression.py'),
            ('binary-in-history',0o664,prefix+'kernel.elf'),
            ('executable-c-source',0o775,prefix+'kernel/src/memory/image_walk.c'),
            ('changed-shell-mode',0o664,prefix+'scripts/test-panic-lock-contention.sh'),
            ('privileged-source',0o4664,prefix+'kernel/src/memory/image_walk.c'),
            ('world-writable-source',0o666,prefix+'kernel/src/memory/image_walk.c')]
        bad=root/'rejected-source';bad.write_text('Never selected.\n')
        for name,mode,destination in cases:
            os.chmod(bad,mode)
            try:store.add(bad,destination,'rejected-mode-fixture',['literal-mode-replay'])
            except ValueError as error:
                E.require(str(error)=='transport input mode','compiler source unrelated rejection: '+name)
            else:raise ValueError('compiler source mode accepted: '+name)
            negatives.append(dict(name=name,reason='transport input mode'))
        for name,mode in paths.items():
            E.require(not R.supported_input_mode(mode,prefix+name,mode^0o010),
                      'compiler source original mode substitution accepted')
            negatives.append(dict(name='original-mode:'+name,reason='literal origin mode differs'))
        store.finish([]);restored=root/'restored';R.materialize(package,restored)
        for source,name,mode in inputs:
            target=restored/name
            E.require(target.read_bytes()==source.read_bytes() and
                stat.S_IMODE(target.stat().st_mode)==mode,'compiler source bytes/mode changed')
    return dict(schema=1,status='PASS',positive=4,negative=negatives,
        transport_sha256=E.sha(Path(R.__file__)),new_guest_boots=0,
        authority='Actual transport store, validator and reconstruction with synthetic source fixtures. No compiler, kernel or VM execution.')

if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--output',type=Path,required=True)
    args=p.parse_args();print(json.dumps(run(args.output),sort_keys=True))
