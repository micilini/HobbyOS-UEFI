#!/usr/bin/env python3
"""Kernel counts and loss receipts independently constrain the binary decoder."""
import copy,gzip,hashlib,importlib.util,json,struct,tempfile
from pathlib import Path
import irq_host_trace_events as T
spec=importlib.util.spec_from_file_location('binary_analysis',Path(__file__).with_name('irq-host-binary-analyze.py'));A=importlib.util.module_from_spec(spec);spec.loader.exec_module(A)

def run():
 with tempfile.TemporaryDirectory() as d:
  p=Path(d);files=[];before={};after={};positions={}
  payload=struct.pack('<I',10<<5|4)+struct.pack('<HBBiq',31,0,0,42,99)
  data=struct.pack('<QQ',1000,len(payload))+payload+b'\0'*(4080-len(payload))
  for cpu in range(12):
   name=f'cpu{cpu}.raw.gz';raw=data if cpu==2 else b''
   with gzip.open(p/name,'wb') as f:f.write(raw)
   files.append(dict(file=name,raw_bytes=len(raw),raw_sha256=hashlib.sha256(raw).hexdigest(),gzip_sha256=hashlib.sha256((p/name).read_bytes()).hexdigest()))
   positions[f'cpu{cpu}']=len(raw)
   before[f'cpu{cpu}']='entries: 0\noverrun: 0\ncommit overrun: 0\ndropped events: 0\nread events: 0\n'
   after[f'cpu{cpu}']=before[f'cpu{cpu}'].replace('read events: 0',f'read events: {int(cpu==2)}')
  manifest={'files':files};(p/'manifest.json').write_text(json.dumps(manifest));(p/'reader-exit.json').write_text(json.dumps(dict(status=0,positions=positions)))
  layouts={31:('sys_enter_gettid',[('common_pid',4,4,True)],'')}
  rows=[];result=A.stream(p,layouts,before,after,rows.append);assert result['events']==1 and len(rows)==1
  negatives=[]
  for name,field,value,reason in [('lost-event','overrun',1,'TRACE_BUFFER_LOSS'),('missing-event','read events',2,'BINARY_KERNEL_RECORD_COUNT'),('undrained-tail','entries',1,'BINARY_UNDRAINED_RECORDS')]:
   changed=copy.deepcopy(after);changed['cpu2']=changed['cpu2'].replace(f'{field}: {1 if field=="read events" else 0}',f'{field}: {value}')
   try:A.stream(p,layouts,before,changed,lambda e:None)
   except ValueError as e:assert str(e)==reason,(name,str(e));negatives.append(name)
   else:raise AssertionError(name)
  changed=copy.deepcopy(manifest);changed['files'][2]['raw_bytes']+=4096;(p/'manifest.json').write_text(json.dumps(changed))
  try:A.stream(p,layouts,before,after,lambda e:None)
  except ValueError as e:assert str(e)=='BINARY_RAW_LENGTH';negatives.append('false-raw-size')
  else:raise AssertionError('size')
  return dict(status='PASS_BINARY_COVERAGE_FIXTURES',positives=1,negatives=negatives,new_qemu_boots=0,timing_acceptance=False)
if __name__=='__main__':print(json.dumps(run(),sort_keys=True))
