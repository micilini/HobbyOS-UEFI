#!/usr/bin/env python3
"""Exercise the exact owned-mount retention admission with real directory inodes."""
import json
import os
from pathlib import Path
import tempfile
import memory_evidence as E
import validation_storage as S


def main():
    key='HOBBYOS_ARTIFACT_STORAGE_DECLARATION';previous=os.environ.get(key)
    cases=[]
    try:
        with tempfile.TemporaryDirectory(prefix='storage-contract-') as root_text, \
             tempfile.TemporaryDirectory(prefix='hobby-tsc-artifacts-',dir='/dev/shm') as backing_text:
            root=Path(root_text);backing=Path(backing_text);(root/'backups').mkdir()
            owner=backing/'owner.json';owner.write_text('{"owner":"test-validation-storage"}\n')
            opened=backing.stat();path=root/'backups/declaration.json'
            original={'schema':1,'kind':'owned-artifact-mount','root':str(root),
                'target':'backups/current','backing':str(backing),'device':opened.st_dev,
                'inode':opened.st_ino,'owner_sha256':E.sha(owner)}
            path.write_text(json.dumps(original));os.environ[key]=str(path)
            assert S.admit_crossing(root,'backups/current',opened)==opened.st_dev
            cases.append('exact-owned-directory')
            for label,field,value,reason in [
                ('wrong-root','root',str(root.parent),'identity'),
                ('wrong-inode','inode',opened.st_ino+1,'replaced'),
                ('wrong-device','device',opened.st_dev+1,'replaced'),
                ('wrong-owner','owner_sha256','0'*64,'owner identity'),
                ('wrong-backing','backing','/tmp/other','backing ownership'),
                ('wrong-target','target','backups/other','declared target')]:
                modified=dict(original);modified[field]=value;path.write_text(json.dumps(modified))
                try:S.admit_crossing(root,'backups/current',opened)
                except ValueError as error:assert reason in str(error)
                else:raise AssertionError(label+' accepted')
                cases.append(label)
            path.write_text(json.dumps(original))
            for relative in ('backups','backups/current/nested'):
                try:S.admit_crossing(root,relative,opened)
                except ValueError as error:assert 'declared target' in str(error)
                else:raise AssertionError('ancestor/nested mount accepted')
                cases.append(relative)
            del os.environ[key]
            try:S.admit_crossing(root,'backups/current',opened)
            except ValueError as error:assert 'unexpected artifact mount' in str(error)
            else:raise AssertionError('undeclared crossing accepted')
            cases.append('undeclared')
    finally:
        if previous is None:os.environ.pop(key,None)
        else:os.environ[key]=previous
    print(json.dumps({'status':'PASS','cases':cases,'mount_operations':0,'retired_files':0}))


if __name__=='__main__':main()
