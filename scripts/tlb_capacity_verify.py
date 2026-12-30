"""Full-population C16 TLB proof; legacy low-word readers stay unchanged."""
import re
import zlib
from numa_verify import require, fields, FNV_INIT, MASK64

BASE=0xffffc000001ff000
ROUNDS=[*range(10),320]
SIZES=[1,2,63,64,65]
SCHEMA={
    'CAPBEGIN':'schema invocation cpus x2apic rounds threshold service_ns deadline_ns root',
    'CAPEND':'invocation status rounds released quarantined',
    'CAPACITY':'invocation window round phase generation first last pages strategy targets ack missing failed send_failed notifications elapsed_ns status low_targets low_ack',
    'CAPCPU':'generation slot apic value root loads success',
    'CAPSET':'generation value root loads success members',
    'X':'data',
    'DEFERRED':'invocation window round token slot queued initial completed generation old_marker handle_released',
    'RETIRE':'invocation window generation data_frames released retained_tables',
}

def decode(trace):
    rows=[]
    for line in trace.splitlines(keepends=True):
        require(line.endswith(b'\n') and len(line)<=768,'TLB_CAP_LINE')
        m=re.fullmatch(rb'(\[TLB\]\[([A-Z]+)\] (.*)) crc=([0-9a-f]{8})\n',line)
        require(m is not None,'TLB_CAP_FORMAT')
        body,tag,text,crc=m.groups();require(zlib.crc32(body)==int(crc,16),'TLB_CAP_CRC')
        tag=tag.decode();row=fields(text.decode())
        require(tag in SCHEMA and set(row)==set(SCHEMA[tag].split()),'TLB_CAP_FIELDS')
        strings={'CAPEND':{'status'},'RETIRE':{'retained_tables'},'X':{'data'},
                 'CAPSET':{'members'}}.get(tag,set())
        require(all(isinstance(value,str if key in strings else int) for key,value in row.items()),
                'TLB_CAP_FIELD_TYPES')
        if tag=='X':
            names='invocation window round pte old new frame_a frame_b marker_a marker_b readers'.split()
            values=row.get('data','').split(':');require(len(values)==len(names),'TLB_CAP_REPLACEMENT_FIELDS')
            row={k:int(v,10 if k in ('invocation','window','round','readers') else 16) for k,v in zip(names,values)}
        rows.append((tag,row))
    require(rows and rows[0][0]=='CAPBEGIN' and rows[-1][0]=='CAPEND','TLB_CAP_ENVELOPE')
    return rows

def expand(rows,schema):
    """Recover each observed response, without synthesizing CPU identities."""
    for tag,row in rows:
        if tag=='CAPCPU':
            require(schema==1,'TLB_CAP_ENCODING')
        if tag!='CAPSET':
            yield tag,row
            continue
        require(schema==2,'TLB_CAP_ENCODING')
        shared=row.copy()
        members=shared.pop('members').split(',')
        require(1<=len(members)<=16,'TLB_CAP_GROUP')
        for member in members:
            require(re.fullmatch(r'(0|[1-9][0-9]{0,9}):(0|[1-9][0-9]{0,9})',member),'TLB_CAP_MEMBER')
            slot,apic=map(int,member.split(':'))
            require(max(slot,apic)<2**32,'TLB_CAP_MEMBER')
            yield 'CAPCPU',dict(shared,slot=slot,apic=apic)

def verify_trace(trace,topology,*,schema=2):
    # This is the current full-population exporter, not a legacy trace reader.
    # Bind the notification rule to the exact request implementation qualified
    # by the actual-C migration controls.
    from numa_integration_current import contract
    contract()
    rows=decode(trace);n=len(topology);begin=rows[0][1];end=rows[-1][1]
    require(set(topology)==set(range(n)) and 1<=n<=2048,'TLB_CAP_TOPOLOGY')
    require(schema in (1,2) and begin['schema']==schema and begin['cpus']==n and begin['rounds']==11 and begin['threshold']==64 and
            begin['service_ns']==1000000000 and begin['deadline_ns']==120000000000 and
            begin['root']>0 and begin['root']%4096==0 and begin['x2apic'] in (0,1),'TLB_CAP_CONTRACT')
    invocation=begin['invocation'];require(0<invocation<2**32,'TLB_CAP_INVOCATION')
    require(end==dict(invocation=invocation,status='PASS',rounds=11,released=2,quarantined=0),'TLB_CAP_END')
    wire_count=len(rows)
    rows=list(expand(rows,schema))
    expected=['CAPBEGIN']
    for round in ROUNDS:
        if round==320:expected+=['DEFERRED']
        expected+=['X']+(['CAPACITY']+['CAPCPU']*n)*4
    expected+=['CAPACITY']+['CAPCPU']*n+['RETIRE','CAPEND']
    require([tag for tag,_ in rows]==expected,'TLB_CAP_POPULATION')
    replacements={r['round']:r for tag,r in rows if tag=='X'}
    require(len(replacements)==11 and set(replacements)==set(ROUNDS),'TLB_CAP_ROUNDS')
    frames=set();ptes=set()
    for round,r in replacements.items():
        require(r['invocation']==invocation and r['window']==r['readers']==0 and
                r['pte']>0 and r['pte']%8==0,'TLB_CAP_PTE')
        a,b=r['frame_a'],r['frame_b'];require(a>0 and b>0 and a!=b and (a|b)%4096==0,'TLB_CAP_FRAMES')
        address=0x000ffffffffff000
        require(r['old']&address==a and r['new']&address==b and r['old']&~address==r['new']&~address,
                'TLB_CAP_REPLACEMENT')
        require(r['marker_a']==0xa000000000000000|(invocation<<24)|round and
                r['marker_b']==0xb000000000000000|(invocation<<24)|round,'TLB_CAP_MARKERS')
        frames.add((a,b));ptes.add(r['pte'])
    require(len(frames)==len(ptes)==1,'TLB_CAP_STORAGE_OWNERSHIP')
    expected_ops=[(r,p) for r in ROUNDS for p in range(4)]+[(2**32-1,0)]
    operations=[];last=0
    for i,(tag,r) in enumerate(rows):
        if tag!='CAPACITY':continue
        round,phase=expected_ops[len(operations)]
        pages=65 if round==2**32-1 else SIZES[round%5]
        require(r['invocation']==invocation and r['window']==0 and r['round']==round and r['phase']==phase,
                'TLB_CAP_OPERATION_ORDER')
        require(r['generation']>last,'TLB_CAP_GENERATION');last=r['generation']
        require(r['first']==BASE and r['last']==BASE+(pages-1)*4096 and r['pages']==pages and
                r['strategy']==(1 if pages<=64 else 2),'TLB_CAP_INTERVAL')
        require(r['targets']==r['ack']==n and all(r[k]==0 for k in ('missing','failed','send_failed','status')) and
                r['low_targets']==r['low_ack']==(1<<min(n,32))-1 and
                0<=r['notifications']<=(0 if n==1 else n) and
                0<=r['elapsed_ns']<1000000000,'TLB_CAP_COMPLETE_SET')
        # The initiator may migrate while IRQs are enabled between targets.
        # A target is visited once; it is executed locally or notified once.
        # Therefore a fixed n-1 notification count is not the service contract.
        samples=[c for _,c in rows[i+1:i+1+n]]
        require([c['slot'] for c in samples]==list(range(n)),'TLB_CAP_CPU_POPULATION')
        for slot,c in enumerate(samples):
            require(c['generation']==r['generation'] and c['apic']==topology[slot][0] and
                    c['root']==begin['root'] and c['success']==1,'TLB_CAP_CPU_IDENTITY')
            if phase in (1,3):
                key='marker_a' if phase==1 else 'marker_b'
                require(c['loads']==pages and c['value']==replacements[round][key],'TLB_CAP_REMOTE_LOAD')
        operations.append(r)
    deferred=next(r for tag,r in rows if tag=='DEFERRED')
    require(deferred['invocation']==invocation and deferred['window']==0 and deferred['round']==320 and
            deferred['token']>0 and 0<=deferred['slot']<8 and deferred['queued']==0 and
            deferred['initial']==1 and deferred['completed']==2 and deferred['handle_released']==1 and
            deferred['generation']==operations[-3]['generation'] and
            deferred['old_marker']==replacements[320]['marker_a'],'TLB_CAP_DEFERRED')
    retired=next(r for tag,r in rows if tag=='RETIRE')
    require(retired==dict(invocation=invocation,window=0,generation=operations[-1]['generation'],
                         data_frames=2,released=2,retained_tables='OWNED'),'TLB_CAP_RETIREMENT')
    return dict(status='PASS',cpus=n,rounds=11,operations=45,responses=45*n,records=wire_count,
                last_generation=last,root=begin['root'],x2apic=begin['x2apic'])

def verify(debug,serial,topology,*,schema=2):
    receipts=re.findall(rb'\[TLB_CAPACITY_TRACE\]\[COMPLETE\] invocation=(\d+) channel=debugcon port=0x402 '
        rb'records=(\d+) bytes=(\d+) fnv1a=0x([0-9a-f]+) status=PASS',serial)
    require(len(receipts)==1,'TLB_CAP_RECEIPT')
    invocation,count,size,digest=receipts[0]
    marker=f'[TLB][CAPBEGIN] schema={schema} invocation='.encode()+invocation+b' '
    require(debug.count(marker)==1,'TLB_CAP_TRACE_START')
    at=debug.index(marker);trace=debug[at:at+int(size)]
    require(len(trace)==int(size) and len(trace.splitlines())==int(count),'TLB_CAP_TRACE_BYTES')
    actual=FNV_INIT
    for byte in trace:actual=((actual^byte)*1099511628211)&MASK64
    require(actual==int(digest,16),'TLB_CAP_TRACE_DIGEST')
    return verify_trace(trace,topology,schema=schema)
