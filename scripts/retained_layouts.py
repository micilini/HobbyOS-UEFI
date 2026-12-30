"""Bind actual compiled readback offsets to the producing sources and ELFs.

Only a verifier that explicitly opens the sealed record can request stored
layouts. Collection and independent compilation never infer this mode from
files on disk, the environment or the availability of a compiler.
"""
from contextlib import contextmanager
from contextvars import ContextVar
import copy
import json
import platform
import subprocess
import tempfile
from pathlib import Path
import memory_evidence as E

ACTIVE = ContextVar('retained_layouts', default=None)
ROLES = ('selftest','production','lock-observed-workloads')
SOURCES = ('tsc-readback-layout.c','reschedule-ipi-readback-layout.c',
           'cpu-topology-readback-layout.c','registry-accounting-layout.c',
           'task-state-layout.c','concurrency_current.py','retained_layouts.py')
KEYS = {'tsc-production','tsc-test','topology','ipi','modal',
        'registry-production','registry-test','task-production','task-test'}


def lookup(name, root=E.ROOT):
    active = ACTIVE.get()
    if active is None:
        return None
    E.require(Path(root).resolve()==E.ROOT and name in KEYS,'LAYOUT_REPLAY_SCOPE')
    return copy.deepcopy(active[name])


def binding(evidence):
    candidates={}
    for role in ROLES:
        directory=evidence/'candidates'/role
        candidate=json.loads((directory/'candidate.json').read_text())
        receipt=json.loads((directory/'build-receipt.json').read_text())
        candidates[role]=dict(identity=E.verify_candidate(candidate,receipt),elf=E.sha(directory/'kernel.elf'))
        E.require(candidates[role]['elf']==candidate['artifacts']['kernel.elf']['sha256'],'LAYOUT_ELF')
    return dict(build=E.identity(E.manifest()),candidates=candidates,
                producers={name:E.sha(E.ROOT/'scripts'/name) for name in SOURCES})


def collect(evidence):
    import task_state_codegen as task
    import registry_accounting_codegen as registry
    import reschedule_ipi_readback as ipi
    import cpu_topology_readback as topology
    import tsc_readback as tsc
    import concurrency_current as modal
    path=evidence/'compiled-layouts.json'
    E.require(ACTIVE.get() is None and not path.exists(),'LAYOUT_COLLECTION_IS_FRESH')
    identity=binding(evidence)
    with tempfile.TemporaryDirectory(prefix='modal-capture-') as tmp:
        layouts={'modal':modal.production_modal_layout(Path(tmp)), 'topology':topology.layout(),
                 'ipi':ipi.layout(E.ROOT),'tsc-production':tsc.layout(E.ROOT,[]),
                 'tsc-test':tsc.layout(E.ROOT,['-DHOBBYOS_SELFTEST=1'])}
    for role,name in ((True,'production'),(False,'test')):
        layouts['task-'+name]=task.layout(role)
        layouts['registry-'+name]=registry.layout(role)
    E.require(set(layouts)==KEYS and identity==binding(evidence),'LAYOUT_COLLECTION_CHANGED')
    compiler=subprocess.check_output(['gcc','--version'],text=True).splitlines()[0]
    E.write(path,dict(schema=1,binding=identity,compiler=compiler,machine=platform.machine(),
                      layouts=layouts,layout_sha256=E.identity(layouts)))
    return E.sha(path)


def verify(evidence):
    path=evidence/'compiled-layouts.json'
    record=json.loads(path.read_text())
    E.require(set(record)=={'schema','binding','compiler','machine','layouts','layout_sha256'}
              and record['schema']==1 and record['binding']==binding(evidence)
              and record['compiler'] and record['machine']=='x86_64'
              and set(record['layouts'])==KEYS and E.identity(record['layouts'])==record['layout_sha256'],
              'LAYOUT_BINDING')
    return dict(status='PASS',sha256=E.sha(path),keys=sorted(KEYS),compiler=record['compiler'])


@contextmanager
def retained(evidence, expected_sha256):
    path=evidence/'compiled-layouts.json'
    E.require(ACTIVE.get() is None and verify(evidence)['sha256']==expected_sha256,'LAYOUT_RECORD_IDENTITY')
    raw=path.read_bytes()
    E.require(__import__('hashlib').sha256(raw).hexdigest()==expected_sha256,'LAYOUT_CHANGED')
    token=ACTIVE.set(json.loads(raw)['layouts'])
    try:
        yield
    finally:
        ACTIVE.reset(token)
