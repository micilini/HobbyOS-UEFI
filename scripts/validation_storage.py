"""Validate one explicitly declared task-owned artifact mount, without mounting it.

Ordinary retention still refuses device crossings. A RAM-backed campaign may
declare its exact directory inode and backing path; no ancestor or nested mount
is admitted. This declaration grants no deletion of the backing directory.
"""
import json
import os
from pathlib import Path
import stat
import memory_evidence as E


def admit_crossing(root, relative, opened):
    declaration=os.environ.get('HOBBYOS_ARTIFACT_STORAGE_DECLARATION')
    E.require(declaration,'unexpected artifact mount')
    root=Path(root).resolve();path=Path(declaration)
    E.require(path.is_relative_to(root/'backups') and path.resolve()==path and
              path.is_file() and not path.is_symlink(),'artifact storage declaration ownership')
    value=json.loads(path.read_text())
    E.require(value.get('schema')==1 and value.get('kind')=='owned-artifact-mount' and
              value.get('root')==str(root),'artifact storage declaration identity')
    target=value['target'];E.safe(target)
    E.require(target.startswith('backups/') and relative==target,
              'artifact mount is not the explicitly declared target')
    backing=Path(value['backing'])
    E.require(backing.parent==Path('/dev/shm') and backing.name.startswith('hobby-tsc-artifacts-') and
              backing.resolve()==backing and not backing.is_symlink(),
              'artifact storage backing ownership')
    expected=(value['device'],value['inode'])
    actual=backing.stat()
    E.require(stat.S_ISDIR(opened.st_mode) and expected==(opened.st_dev,opened.st_ino)==
              (actual.st_dev,actual.st_ino),'artifact storage mount was replaced')
    owner=backing/'owner.json'
    E.require(owner.is_file() and not owner.is_symlink() and E.sha(owner)==value['owner_sha256'],
              'artifact storage owner identity differs')
    return opened.st_dev
