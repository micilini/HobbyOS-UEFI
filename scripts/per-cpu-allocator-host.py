#!/usr/bin/env python3
"""Compile and execute the actual backends with controlled CPU and IRQ seams."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import time

CASES = ('bootstrap frames objects pressure physical lifetime owned pending race '
         'overlap traffic bypass collectors spill churn prefix capacity').split()
MODES = {'normal': [], 'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan': ['-fsanitize=address', '-fno-omit-frame-pointer']}
# Mutations must compile and reach their own diagnostic in every mode.
MUTANTS = [
    ('first-slack','heap.c','if (prefer_exact && b->size != req_size',
     'if (false && prefer_exact && b->size != req_size','capacity','exact-class'),
    ('slack-spare','heap.c','if (!b || (b->size != object_sizes[cls] && !heap_can_split(b, object_sizes[cls])))',
     'if (!b)','capacity','spare-fit'),
    ('slack-client','heap.c','first->size != object_sizes[cls] ||',
     'false ||','capacity','tail-fallback'),
    ('closed-prefix','pmem.c','cache_open(&g_frame_domain);\n    for (;;) {',
     'if (o->cursor) cache_open(&g_frame_domain);\n    for (;;) {','prefix','prefix-blocked'),
    ('optimistic-only','heap.c','cache_close(&g_object_domain);\n    return heap_walk(out, &changed, true);',
     'return false;','churn','snapshot-progress'),
    ('spill-object','heap.c','else CACHE_EVENT(g_object_domain, slot, local);',
     'CACHE_EVENT(g_object_domain, slot, local);','spill','object-spill'),
    ('spill-frame','pmem.c','if (!excess) CACHE_EVENT(g_frame_domain, slot, local);',
     'CACHE_EVENT(g_frame_domain, slot, local);','spill','frame-spill'),
    ('early-open','allocator_cache.h','__atomic_sub_fetch(&domain->paused, 1, __ATOMIC_SEQ_CST);',
     '__atomic_store_n(&domain->paused, 0, __ATOMIC_SEQ_CST);','collectors','early-reopen'),
    ('early-bitmap','pmem.c','if (released) {\n                excess = entry_count(lane)',
     'if (released) {\n                bitmap_set(&g_bitmap,address/PAGE_SIZE,false);\n                excess = entry_count(lane)',
     'frames','cached-bitmap'),
    ('drop-batch','pmem.c','n < CACHE_BATCH; ++i) {','n < 2; ++i) {','physical','frame-batch'),
    ('owner','heap.c','object_refill(b, cache_slot(), cls);','object_refill(b, cache_slot()==1 ? 0 : cache_slot(), cls);',
     'bootstrap','repin-refill'),
    ('interior','heap.c','if (!entry || address != payload) {',
     'if (!entry || address != payload) { return true;','objects','exact-pointer'),
    ('aligned','heap.c','aligned_header.canary == expected_canary &&',
     '(expected_canary || aligned_header.canary) &&','objects','canary'),
    ('retire','heap.c','lock_validator_retire_range(ptr, b->size);','(void)ptr;','lifetime','logical-retirement'),
    ('summing','pmem.c','out->cached_frames = frame_cached_locked();',
     'out->cached_frames = 2 * frame_cached_locked();','frames','frame-census'),
    ('lost-return','pmem.c','frame_return_locked(address / PAGE_SIZE);',
     '(void)address;','pressure','peer-drain'),
    ('partial-pressure','pmem.c','s < HOBBYOS_MAX_CPUS; ++s)\n        for (unsigned i = 0; i < CACHE_WIDTH; i += CACHE_BATCH)',
     's < 1; ++s)\n        for (unsigned i = 0; i < CACHE_WIDTH; i += CACHE_BATCH)','pressure','peer-drain'),
    ('recache','allocator_cache.h','return __atomic_load_n(&domain->paused, __ATOMIC_SEQ_CST) != 0;',
     '(void)domain; return false;','bypass','pressure-bypass'),
    ('dma','pmem.c','|| dma_protected(address)', '|| (dma_protected(address) && !address)','physical','dma-owner'),
    ('unit-constrained','pmem.c','{ return allocate_range(count, alignment_frames, 0, limit, physical); }',
     '{ if(count==1 && alignment_frames==1){*physical=(uintptr_t)pmm_alloc_frame();return true;} return allocate_range(count, alignment_frames, 0, limit, physical); }',
     'physical','constrained-bypass'),
    ('wrong-if','allocator_cache.h','irq_restore(flags);','irq_restore(flags | 512);','objects','restore-if'),
    ('overflow','heap.c','if (size > SIZE_MAX - alignment ||',
     'if (size == SIZE_MAX - 8u) return (void *)1;\n    if (size > SIZE_MAX - alignment ||','objects','size-bound'),
    ('class-bound','heap.c','object_sizes[i] == size','object_sizes[i] == size || object_sizes[i] + 16 == size',
     'objects','ordinary-bound'),
    ('repeat-free','heap.c','if (!entry_claim(entry, payload | CACHE_LIVE, payload | CACHE_RETURNING)) {',
     'if (!entry_claim(entry, payload | CACHE_LIVE, payload | CACHE_RETURNING)) { return true;',
     'objects','duplicate-object'),
]

def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()

def execute(folder, name, argv, env):
    start = time.time_ns()
    with (folder/(name+'.stdout')).open('xb') as out, (folder/(name+'.stderr')).open('xb') as err:
        result = subprocess.run(argv, stdout=out, stderr=err, env=env, timeout=90)
    row = dict(name=name, argv=argv, started=start, ended=time.time_ns(), exit=result.returncode,
               stdout=sha(folder/(name+'.stdout')), stderr=sha(folder/(name+'.stderr')))
    (folder/(name+'.json')).write_text(json.dumps(row, sort_keys=True))
    return result.returncode, (folder/(name+'.stdout')).read_text(), (folder/(name+'.stderr')).read_text()

def run(root):
    root.mkdir(parents=True)
    env = dict(os.environ, ASAN_OPTIONS='detect_leaks=1:halt_on_error=1:abort_on_error=1',
               UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
    spec = dict(cases=CASES, modes=MODES, mutations=MUTANTS, gcc=sha(Path(shutil.which('gcc'))),
                sanitizers={k:env[k] for k in ('ASAN_OPTIONS','UBSAN_OPTIONS')})
    (root/'plan.json').write_text(json.dumps(spec,indent=2))
    rows = []
    for mode, flags in MODES.items():
        for mutation in [None, *MUTANTS]:
            label = mutation[0] if mutation else 'original'
            directory = root/mode/label
            directory.mkdir(parents=True)
            source = Path('kernel/src')
            if mutation:
                _, file, old, new, case, cause = mutation
                source = directory/'src'
                (source/'memory').mkdir(parents=True)
                for basename in ('pmem.c', 'heap.c', 'allocator_cache.h'):
                    data = (Path('kernel/src/memory')/basename).read_text()
                    if file == basename:
                        assert data.count(old)==1,(label,data.count(old))
                        data = data.replace(old,new)
                    (source/'memory'/basename).write_text(data)
            binary = directory/'test'
            argv = ['gcc','-std=gnu11','-O2','-g','-pthread','-Wall','-Wextra','-Werror',
                    '-DHOBBYOS_SELFTEST=1','-DHOBBYOS_LOCK_VALIDATOR=1','-ffunction-sections',
                    '-fdata-sections','-Wl,--gc-sections','-no-pie','-I'+str(source),
                    '-iquote','kernel/src/memory','-Ikernel/src', *flags,
                    'scripts/per-cpu-allocator-host.c','kernel/src/utils/bitmap.c',
                    'kernel/src/core/lock_graph.c','-o',str(binary)]
            status, out, err = execute(directory,'compile',argv,env)
            if status: raise ValueError((mode,label,'build',err[-1200:]))
            digest = sha(binary)
            for name in [case] if mutation else CASES:
                status, out, err = execute(directory,name,[str(binary),name],env)
                if mutation:
                    ok = (status,out,err)==(41,'','REFUSED '+cause+'\n')
                elif name in ('owned','pending'):
                    ok = (status,out,err)==(17,'DETECTED live-embedded-lock\n','')
                else:
                    ok = (status,out,err)==(0,'PASS '+name+'\n','')
                if not ok: raise ValueError((mode,label,name,status,out[-200:],err[-800:]))
                rows.append(dict(mode=mode,case=name,variant=label,binary=digest,exit=status))
    report = dict(executions=len(rows), scenarios=len(CASES), mutations=len(MUTANTS),
                  compilations=len(MODES)*(1+len(MUTANTS)), rows=rows)
    (root/'results.json').write_text(json.dumps(report,sort_keys=True))
    print('Allocator C PASS',len(rows),'executions',len(CASES),'scenarios',len(MUTANTS),'mutants')

if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('directory',type=Path)
    run(parser.parse_args().directory.resolve())
