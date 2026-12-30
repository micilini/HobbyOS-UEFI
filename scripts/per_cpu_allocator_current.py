"""Per-CPU allocator contract rooted in the accepted queued spinlock tree."""
import os
import memory_evidence as E
import queued_spinlock_current as QUEUE
from queued_spinlock_current import TIMERS

NAME = 'per-cpu-allocator'
BASE = 'c2b55b8be7e73609e6f82f41b60ad1d4e3e88b0b'
TREE = 'dc29b94b2979119affd8452bf706c7993ac71867'
BRANCH = TIMERS.BRANCH
FILE = 'scripts/per-cpu-allocator-contract.json'
WORKLOAD = 'scripts/per-cpu-allocator-workload-spec.json'
PREDECESSOR = QUEUE.FILE
PLACEMENT = TIMERS.PLACEMENT
LIFETIME = TIMERS.LIFETIME
IDLE = TIMERS.IDLE
CLASSES = TIMERS.CLASSES
REMOTE = TIMERS.REMOTE
COMMANDS = TIMERS.COMMANDS
LOADED_COMMANDS = TIMERS.LOADED_COMMANDS
LOADED_ITERATIONS = TIMERS.LOADED_ITERATIONS
LOADED_WORKERS = TIMERS.LOADED_WORKERS
CLASS_COMMANDS = TIMERS.CLASS_COMMANDS
CLASS_LOADED = TIMERS.CLASS_LOADED
IDLE_COMMANDS = TIMERS.IDLE_COMMANDS


def enabled():
    selected = os.environ.get('PER_CPU_ALLOCATOR_CONTRACT')
    E.require(selected in (None, NAME), 'ALLOCATOR_UNKNOWN_CONTRACT')
    E.require(not selected or QUEUE.enabled(), 'ALLOCATOR_REQUIRES_QUEUE')
    return selected == NAME
