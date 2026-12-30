"""Bounded idle selection on top of the accepted global class contract."""
import os

import global_class_current as CLASSES
import memory_evidence as E

NAME = 'scheduler-idle-pull'
BASE = 'dbce12b9bb9c030e86da71f8007a899d9303794d'
TREE = '03b5c3afe3e47d8bfe7f5082c9896b8ebfda6265'
BRANCH = CLASSES.BRANCH
FILE = 'scripts/idle-pull-contract.json'
WORKLOAD = 'scripts/idle-pull-workload-spec.json'
PREDECESSOR = CLASSES.FILE
REMOTE = CLASSES.REMOTE
COMMANDS = CLASSES.COMMANDS
LOADED_COMMANDS = CLASSES.LOADED_COMMANDS
LOADED_ITERATIONS = CLASSES.LOADED_ITERATIONS
LOADED_WORKERS = CLASSES.LOADED_WORKERS
CLASS_COMMANDS = CLASSES.CLASS_COMMANDS
CLASS_LOADED = CLASSES.CLASS_LOADED
IDLE_COMMANDS = ('taskdiag idle-pull',)


def enabled():
    selected = os.environ.get('IDLE_PULL_CONTRACT')
    E.require(selected in (None, NAME), 'IDLE_PULL_UNKNOWN_CONTRACT')
    E.require(not selected or CLASSES.enabled(), 'IDLE_PULL_REQUIRES_GLOBAL_CLASS')
    return selected == NAME
