#!/usr/bin/env python3
"""C15 actual scheduler callers, real locks/threads and causal mutations."""
import argparse
import json
from pathlib import Path
import signal
import per_cpu_evidence as V

CASES='spans creation-a creation-b creator affinity offline disabled no-hint absent single mapping tie topology-priority stale-hint wake-a wake-b last busy-local wake-no-hint wake-disabled wake-offline idle-remote periodic'.split()

def producer():
    n=V.module('load-balance-host').producer()
    n.HARNESS['scheduler']='scripts/numa-scheduler-host.c'
    n.MARKERS['scheduler']='NUMA_SCHEDULER_HOST PASS'
    header='kernel/src/core/scheduler_numa.h'
    sched=n.SCHEDULER
    faults=[
        ('ignore-distance',header,'return ad<bd;','return false && ad<bd;','creation-b','creation_memory_tie'),
        ('reverse-distance',header,'return ad<bd;','return ad>bd;','creation-a','creation_memory_tie'),
        ('transpose',header,'p->distances[(size_t)a*p->node_count+memory]','p->distances[(size_t)memory*p->node_count+a]','spans','directed_not_transposed'),
        ('mixed-span',header,'(node!=NUMA_NODE_NONE && node!=r->node)','(false && node!=NUMA_NODE_NONE && node!=r->node)','spans','mixed_stack_refused'),
        ('hole',header,'r->first>cursor ||','false ||','spans','hole_stack_refused'),
        ('truncate-span',header,'cursor==end ? node : NUMA_NODE_NONE','node','spans','partial_stack_refused'),
        ('tie-reorders',header,'return ad<bd;','return ad<=bd;','tie','creation_memory_tie'),
        ('stale-life',sched,'task->memory_node_lifecycle!=task->lifecycle_generation','(false && task->memory_node_lifecycle!=task->lifecycle_generation)','stale-hint','stale_hint_ignored'),
        ('mutant-disabled',sched,'if (task->test_numa_disable) return NUMA_NODE_NONE;','if (false && task->test_numa_disable) return NUMA_NODE_NONE;','disabled','creation_memory_tie'),
        ('cross-topology',sched,'map->level[candidate]==map->level[previous] &&','true &&','topology-priority','creation_memory_tie'),
        ('wake-first',sched,'scheduler_memory_prefer(task,task->last_cpu_slot,slot,best)) best=slot;','(false && scheduler_memory_prefer(task,task->last_cpu_slot,slot,best))) best=slot;','wake-b','wake_memory_tie'),
        ('creation-no-hint',sched,'if (options->test_numa_no_hint) t->memory_node=NUMA_NODE_NONE;','if (false && options->test_numa_no_hint) t->memory_node=NUMA_NODE_NONE;','no-hint','creation_memory_tie'),
    ]
    n.MUTANTS=[(name,path,before,after,'scheduler',(case,),-signal.SIGABRT,'TASK_SCHED_ASSERT '+oracle)
               for name,path,before,after,case,oracle in faults]
    compile_base=n.compile_arguments
    def compile_arguments(target,mode,binary,mutation=None,source_root=n.ROOT):
        args=compile_base(target,mode,binary,mutation if not mutation or mutation[0]!=header else None,source_root)
        if mutation and mutation[0]==header:args[1:1]=['-include',str(mutation[1])]
        return args
    n.compile_arguments=compile_arguments
    inputs_base=n.inputs
    def inputs():
        files=inputs_base()
        for p in (header,'scripts/numa-scheduler-host.c','scripts/test-numa-scheduler-host.py',
                  'kernel/src/acpi/numa_plan.h','kernel/src/core/task.h','kernel/src/core/kernel_init.c',
                  'kernel/src/memory/kernel_stack.c','kernel/src/core/scheduler.h'):
            files[p]=n.sha(n.ROOT/p)
        return dict(sorted(files.items()))
    n.inputs=inputs
    def population():
        rows=[]
        for mode in n.MODES:
            rows.extend((case+'-'+mode,'scheduler',mode,(case,),0,None,None) for case in CASES)
            rows.extend((name+'-'+mode,target,mode,args,status,predicate,(path,name+'.c'))
                for name,path,_,_,target,args,status,predicate in n.MUTANTS)
        if len({row[0] for row in rows})!=len(rows):
            raise ValueError('NUMA_HOST_DUPLICATE_CASE_NAME')
        return rows
    n.population=population
    return n

if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('mode',choices=('run','verify'));p.add_argument('--evidence',type=Path,required=True)
    a=p.parse_args();n=producer()
    if a.mode=='run':n.run(a.evidence)
    print(json.dumps(n.verify(a.evidence),sort_keys=True))
