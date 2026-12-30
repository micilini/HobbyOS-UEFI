"""Lifecycle ownership and nonblocking selection under a common cut."""
import os

import idle_pull_current as IDLE
import memory_evidence as E

NAME = 'scheduler-task-lifecycle'
BASE = '66831fad6e6153e37c870e1a704e86f3f2a9c80d'
TREE = '167a65a34cc8cf8537bdf863778aa553507f89bf'
BRANCH = IDLE.BRANCH
FILE = 'scripts/task-lifecycle-contract.json'
WORKLOAD = 'scripts/task-lifecycle-workload-spec.json'
PREDECESSOR = IDLE.FILE
REMOTE = IDLE.REMOTE
CLASSES = IDLE.CLASSES
COMMANDS = IDLE.COMMANDS
LOADED_COMMANDS = IDLE.LOADED_COMMANDS
LOADED_ITERATIONS = IDLE.LOADED_ITERATIONS
LOADED_WORKERS = IDLE.LOADED_WORKERS
CLASS_COMMANDS = IDLE.CLASS_COMMANDS
CLASS_LOADED = IDLE.CLASS_LOADED
IDLE_COMMANDS = IDLE.IDLE_COMMANDS


def enabled():
    selected = os.environ.get('TASK_LIFECYCLE_CONTRACT')
    E.require(selected in (None, NAME), 'TASK_LIFECYCLE_UNKNOWN_CONTRACT')
    E.require(not selected or IDLE.enabled(), 'TASK_LIFECYCLE_REQUIRES_IDLE')
    return selected == NAME
