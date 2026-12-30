#!/usr/bin/env python3
"""Compile and execute the shared graph C, including semantic source mutations."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import time

ROOT=Path(__file__).resolve().parents[1]
SOURCE=ROOT/'kernel/src/core/lock_graph.c'
TEST=ROOT/'scripts/lock-graph-host.c'
MUTANTS={
 'collection-identity':('a.collection != b.collection ||', 'false ||', 'collection-identity'),
 'collection-required':('!a.collection ||', 'false ||', 'collection-missing-identity'),
 'interrupted-try-owner':(' &&\n            same_context(&g->held[c->cpu][i].context, c)', '', 'interrupt-try-release-owner'),
 'false-class':('g->instances[index].class_id != expected_class','expected_class == UINT32_MAX','false-class-annotation'),
 'successful-try-order':('old->class_id == p->class_id && old->address >= p->address)', 'old->class_id == p->class_id && false)', 'same-class-try-order'),
 'clock-cpu-identity':('if (a.cpu != cpu || !duration(a, b, &value))', 'if ((cpu == UINT32_MAX) || !duration(a, b, &value))', 'wrong-clock-cpu'),
 'irq-try-classification':('if (c->irq && blocking) g->irq_classes |= bit;','if (c->irq) g->irq_classes |= bit;','irq-try-no-blocking-usage'),
 'transitive-cycle':('if (from == to || (g->reachable[to] & a))','if (from == to)','transitive-cycle'),
 'reverse-instance':('if (old->address >= address)','if (false)','same-class-order'),
 'live-reinitialization':('if (p->pending || p->owned) e = fail','if (false) e = fail','reinit-live'),
 'pending-destruction':('(g->instances[i].owned || g->instances[i].pending)','(g->instances[i].owned)','destroy-pending'),
 'stale-generation':('g->instances[index].generation == generation;','generation != 0;','stale-generation'),
 'non-lifo-removal':('g->held[cpu][n-1] = g->held[cpu][n];','g->held[cpu][n-1] = g->held[cpu][n-1];','non-lifo'),
 'failed-try-reference':('else { --p->pending; remove_entry(g, c->cpu, n); }','else { --p->pending; }','failed-try-owner'),
 'late-irq-use':('if (change && !irq_compatible(g))','if (false && change && !irq_compatible(g))','unsafe-then-irq'),
 'irq-transitive':('(g->reachable[a] & g->enabled_classes))','(false && (g->reachable[a] & g->enabled_classes)))','late-transitive-irq'),
 'enable-held':('enabled.enabled = true;','enabled.enabled = false;','enable-held-irq-class'),
 'transfer-sequence':('h->transfer_sequence != sequence ||','(!sequence) ||','invalid-transfer'),
 'context-apic':('a->apic == b->apic','true','invalid-transfer'),
 'statistics-sum':('s->wait_total += value;','s->wait_total += 0;','statistics-population'),
 'timestamp-epoch':('a.epoch != b.epoch ||','false ||','invalid-timestamp'),
 'snapshot-inflight':('*pending += g->instances[i].pending;','*pending += 0;','snapshot-pending'),
}
if 'static bool instance_precedes(' in SOURCE.read_text():
 # The shared comparator preserves uintptr ordering for every legacy class;
 # task-state keys have an additional independent causal suite.
 MUTANTS['successful-try-order']=(
  'old->class_id == p->class_id && !instance_precedes(old, p))',
  'old->class_id == p->class_id && false)', 'same-class-try-order')
 MUTANTS['reverse-instance']=('if (!instance_precedes(old, p))','if (false)','same-class-order')
if '(*lock_graph_held(g,cpu,n-1)) =' in SOURCE.read_text():
 # Keep the same faults when the diagnostic uses the checked slot accessor.
 MUTANTS['interrupted-try-owner']=(
  ' &&\n            same_context(&lock_graph_held(g,c->cpu,i)->context, c)', '', 'interrupt-try-release-owner')
 MUTANTS['non-lifo-removal']=(
  '(*lock_graph_held(g,cpu,n-1)) = (*lock_graph_held(g,cpu,n));',
  '(*lock_graph_held(g,cpu,n-1)) = (*lock_graph_held(g,cpu,n-1));','non-lifo')
def sha(p):return hashlib.sha256(p.read_bytes()).hexdigest()
def write(p,v):p.write_text(json.dumps(v,indent=2,sort_keys=True)+'\n')
def run(output):
 output=Path(output).resolve();output.mkdir(parents=True,exist_ok=False)
 inputs={str(p.relative_to(ROOT)):sha(p) for p in [SOURCE,TEST,ROOT/'kernel/src/core/lock_graph.h',ROOT/'kernel/src/smp/cpu_limits.h',Path(__file__).resolve()]}
 rows=[]
 def command(name,argv):
  start=time.monotonic();p=subprocess.run(argv,cwd=ROOT,capture_output=True,text=True,timeout=180)
  (output/(name+'.log')).write_text(p.stdout+p.stderr)
  row={'name':name,'argv':list(map(str,argv)),'exit':p.returncode,'seconds':time.monotonic()-start,'log':name+'.log','sha256':sha(output/(name+'.log'))};rows.append(row);write(output/'commands.json',rows)
  return p
 for role,extra in [('normal',[]),('ubsan',['-fsanitize=undefined','-fno-sanitize-recover=all']),('asan',['-fsanitize=address','-fno-sanitize-recover=all'])]:
  exe=output/role
  cmd=['cc','-std=gnu11','-O2','-g','-Wall','-Wextra','-Werror','-pthread','-fno-omit-frame-pointer','-no-pie',*extra,str(TEST),str(SOURCE),'-o',str(exe)]
  p=command(role+'-compile',cmd);assert p.returncode==0,p.stderr
  p=command(role+'-execute',[str(exe)]);assert p.returncode==0 and p.stdout=='PASS actual-C cases=47 exhaustive_graphs=4096 concurrent_threads=8 acquisitions=8000\n',p.stdout+p.stderr
 original=SOURCE.read_text();mutants=[]
 for name,(old,new,reason) in MUTANTS.items():
  assert original.count(old)==1,(name,original.count(old));path=output/(name+'.c');path.write_text(original.replace(old,new));exe=output/name
  cmd=['cc','-std=gnu11','-O2','-g','-Wall','-Wextra','-Werror','-pthread','-no-pie','-I',str(SOURCE.parent),str(TEST),str(path),'-o',str(exe)]
  p=command(name+'-compile',cmd);assert p.returncode==0,p.stderr
  p=command(name+'-execute',[str(exe)]);assert p.returncode==1 and p.stderr.startswith('REJECT '+reason+' line='),(name,p.returncode,p.stdout,p.stderr)
  mutants.append({'name':name,'source':path.name,'sha256':sha(path),'reason':reason})
 assert all(sha(ROOT/p)==h for p,h in inputs.items())
 result={'status':'PASS_ACTUAL_C','inputs':inputs,'executions':3,'cases_per_execution':47,'exhaustive_graphs_per_execution':4096,'mutants':mutants,'commands':rows,'scope':'Hosted algorithm and concurrent publication; architectural context supplied by harness, no guest boot credit.'}
 write(output/'result.json',result);return result
if __name__=='__main__':
 parser=argparse.ArgumentParser();parser.add_argument('--evidence',type=Path,required=True);args=parser.parse_args();print(json.dumps(run(args.evidence)))
