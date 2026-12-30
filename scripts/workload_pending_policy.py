"""Source-qualified task-state publication bounds for three frozen W1 builds.

This is an explicit reader policy, never inferred from a failing capture.
The ordinary readers retain their earlier allowlist and byte-identical output.
"""
import hashlib
from pathlib import Path
from serial_workload_control import require

PROFILE = 'task-state-pending-v1'
SOURCES = {
    '2f8250f144642c1a': '2f8250f144642c1a1db1b3462f0845c2f4b4b6a112149a52afd4d1bf3463cdfd',
    'eb230ce3b76bfce2': 'eb230ce3b76bfce2ed5295279176158e5b41f7ced8e1336f80f87e5e530e0090',
    'cb70096e2ef0a5a0': 'cb70096e2ef0a5a047100e617a25b7480cc50a5b4e5bddd4ba483ad48bca7d38',
}


def qualify(source, source_id, cpus=24):
    require(source_id in SOURCES and cpus == 24, 'PENDING_SOURCE_OR_POPULATION')
    source = Path(source).resolve()
    paths = [Path('makefile'), Path('scripts/serial-build-id.py')]
    for directory in ('kernel', 'shared', 'bootloader'):
        root = source/directory
        require(root.is_dir() and not root.is_symlink(), 'PENDING_SOURCE_DIRECTORY')
        for p in root.rglob('*'):
            require(not p.is_symlink(), 'PENDING_SOURCE_SYMLINK')
            if p.suffix in ('.c', '.h', '.S', '.ld'):
                paths.append(p.relative_to(source))
    digest = hashlib.sha256()
    for path in sorted(paths):
        p = source/path
        require(p.is_file() and not p.is_symlink(), 'PENDING_SOURCE_FILE')
        digest.update(path.as_posix().encode()+b'\0'+hashlib.sha256(p.read_bytes()).digest())
    require(digest.hexdigest() == SOURCES[source_id], 'PENDING_SOURCE_IDENTITY')
    # In these exact trees all task-state entry is IF-clear and spin acquisition
    # is preemption-pinned. A CPU can have only one unpublished acquisition.
    # The graph admits at most 32 entries/CPU for this class. The newer graph's
    # marker overflow exception is exclusively RUNQUEUE, never TASK_STATE.
    return dict(profile=PROFILE, source_id=source_id, source_sha256=digest.hexdigest(),
                class_id=40, class_name='task-state', per_cpu_depth=32,
                participating_cpus=cpus, task_state_entries=cpus*32,
                maximum_pending_publishers=cpus-1,
                authority='Compatible aggregate publication after the inner cut; no exact CPU or instruction order attribution')
