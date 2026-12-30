#!/usr/bin/env python3
"""Causal negatives for the raw transport; synthetic events are not host evidence."""
import copy,json,struct,tempfile
from pathlib import Path
import irq_host_binary as B
from irq_host_trace_events import require


def page(records, timestamp=1000):
 data=b''.join(records)
 return struct.pack('<QQ',timestamp,len(data))+data+b'\0'*(4080-len(data))


def event(delta=10, number=31, pid=42):
 return struct.pack('<I', (delta<<5)|4)+struct.pack('<HBBiq',number,0,0,pid,99)


def run():
 positives=[];negatives=[]
 with tempfile.TemporaryDirectory() as d:
  path=Path(d)/'cpu2.raw'
  def read(data):path.write_bytes(data);return list(B.payloads(path))
  original=page([event(),event(20)])
  rows=read(original);require([r[0] for r in rows]==[1010,1030],'BASE_TIMESTAMP');positives.append('native-kbuffer-two-events')
  rows=read(page([struct.pack('<II',(4<<5)|30,2),event()]))
  require(rows[0][0]==1000+(2<<27)+4+10,'EXTENDED_TIMESTAMP');positives.append('time-extend')
  rows=read(page([struct.pack('<II',(17<<5)|31,3),event()]))
  require(rows[0][0]==(3<<27)+17+10,'ABSOLUTE_TIMESTAMP');positives.append('time-stamp')
  require(read(page([]))==[],'EMPTY_PAGE');positives.append('empty-page')
  rows=read(page([event(),struct.pack('<II',29,8)+b'\0'*4]));require(len(rows)==1,'PADDING');positives.append('padding')
  def negative(name,data,reason):
   try:read(data)
   except ValueError as e:
    require(str(e)==reason,'WRONG_NEGATIVE:'+name+':'+str(e));negatives.append({'name':name,'reason':reason})
   else:raise ValueError('NEGATIVE_ACCEPTED:'+name)
  negative('truncated-page',original[:-1],'TRUNCATED_BINARY_PAGE')
  x=bytearray(original);struct.pack_into('<Q',x,8,1<<31);negative('lost-events',x,'BINARY_LOST_EVENTS')
  x=bytearray(original);struct.pack_into('<Q',x,8,4092);negative('commit-outside-page',x,'INVALID_BINARY_COMMIT')
  x=bytearray(original);struct.pack_into('<Q',x,8,1<<29);negative('unknown-header-flag',x,'UNSUPPORTED_BINARY_PAGE_FLAGS')
  negative('record-outside-commit',page([struct.pack('<I',28)]),'BINARY_RECORD_OUTSIDE_COMMIT')
  negative('zero-length-record',page([struct.pack('<II',0,0)]),'INVALID_BINARY_RECORD_LENGTH')
  negative('duplicate-event-time',page([event(),event(0)]),'DUPLICATE_OR_REVERSED_CPU_EVENT')
  negative('duplicated-page',original+original,'DUPLICATE_OR_REVERSED_CPU_EVENT')
  changed=read(page([event(11),event(20)]));require(changed!=read(original),'CHANGED_ENDPOINT_IGNORED');negatives.append({'name':'endpoint-mutation','reason':'TIMELINE_CHANGED'})
  layout={31:('sys_enter_gettid',[('common_pid',4,4,True),('__syscall_nr',8,8,True)],'')}
  row=read(original)[0];out=B.decode(*row,2,layout);require(out['pid']==42 and out['cpu']==2 and out['tsc']==1010,'EVENT_FORMAT');positives.append('captured-format-field-decoding')
  bad=bytearray(row[2]);struct.pack_into('<H',bad,0,32)
  try:B.decode(row[0],row[1],bad,2,layout)
  except ValueError as e:require(str(e)=='UNDECLARED_BINARY_EVENT','ID_REASON');negatives.append({'name':'wrong-event-id','reason':str(e)})
  else:raise ValueError('WRONG_ID_ACCEPTED')
  bad=copy.deepcopy(layout);bad[31][1].append(('oversize',40,8,True))
  try:B.decode(*row,2,bad)
  except ValueError as e:require(str(e)=='BINARY_FIELD_BOUNDS','FIELD_REASON');negatives.append({'name':'wrong-format','reason':str(e)})
  else:raise ValueError('WRONG_FORMAT_ACCEPTED')
  fork_layout={304:('sched_process_fork',[('common_pid',4,4,True),('parent_pid',12,4,True),('child_pid',20,4,True)],'')}
  fork=struct.pack('<HBBiIiIi',304,0,0,42,0,42,0,43)
  decoded=B.decode(1000,16,fork,2,fork_layout)
  require(decoded['parent']==42 and decoded['child']==43,'ACTUAL_PARENT_PID_FIELD');positives.append('actual-linux-fork-parent-pid-field')
  changed=bytearray(fork);struct.pack_into('<i',changed,12,44)
  try:B.decode(1000,16,changed,2,fork_layout)
  except ValueError as e:require(str(e)=='FORK_PARENT_CONTEXT','FORK_REASON');negatives.append({'name':'wrong-fork-parent-context','reason':str(e)})
  else:raise ValueError('WRONG_FORK_CONTEXT_ACCEPTED')
  import irq_host_trace_events as T
  request=[dict(kind='sys_enter_ioctl',pid=42,cmd=0xaea2,arg=2611200)]
  require(T.unit_scale(request,{42},True,2611200)['nonzero_frequency_requests']==1,'NATIVE_RATE_REQUEST');positives.append('explicit-native-rate-has-unit-scale')
  for name,proof in [('missing-native-rate-proof',None),('different-native-rate',2600000)]:
   try:T.unit_scale(request,{42},True,proof)
   except ValueError as e:require(str(e)=='UNPROVEN_TSC_SCALE_CHANGE','SCALE_REASON');negatives.append({'name':name,'reason':str(e)})
   else:raise ValueError('UNPROVEN_RATE_ACCEPTED')
 return {'status':'PASS_BINARY_TRANSPORT_FIXTURES','positives':positives,'negatives':negatives,'new_qemu_boots':0,'timing_acceptance':False}

if __name__=='__main__':print(json.dumps(run(),sort_keys=True))
