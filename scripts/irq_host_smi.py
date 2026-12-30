"""Read-only Intel SMI-count brackets; never a guest timing qualification."""
import os
from pathlib import Path
import time
from irq_host_trace_events import require


def snapshot(cpus):
    cpuinfo=Path('/proc/cpuinfo').read_text()
    vendors=[line.split(':',1)[1].strip() for line in cpuinfo.splitlines() if line.startswith('vendor_id')]
    require(vendors and set(vendors)=={'GenuineIntel'},'SMI_COUNTER_VENDOR')
    rows=[]
    for cpu in cpus:
        fd=os.open('/dev/cpu/%d/msr'%cpu,os.O_RDONLY|os.O_CLOEXEC)
        try:
            before=time.monotonic_ns()
            data=os.pread(fd,8,0x34)
            after=time.monotonic_ns()
        finally:os.close(fd)
        require(len(data)==8,'SMI_COUNTER_READ_LENGTH')
        count=int.from_bytes(data,'little')
        require(count<2**32,'SMI_COUNTER_RESERVED_BITS')
        rows.append(dict(cpu=cpu,count=count,before_monotonic_ns=before,after_monotonic_ns=after))
    return dict(schema=1,register=0x34,access='O_RDONLY',vendor='GenuineIntel',
                host_boot_id=Path('/proc/sys/kernel/random/boot_id').read_text().strip(),
                online=Path('/sys/devices/system/cpu/online').read_text().strip(),rows=rows)


def compare(before,after,cpus,begin,end,host_boot_id):
    require(type(begin) is int and type(end) is int and begin<end,'SMI_BRACKET_ORDER')
    require(cpus and all(type(c) is int and c>=0 for c in cpus) and len(set(cpus))==len(cpus),'SMI_EXPECTED_CPUS')
    for reading in (before,after):
        require(reading['schema']==1 and reading['register']==0x34 and reading['access']=='O_RDONLY' and
                reading['vendor']=='GenuineIntel','SMI_READER_CONTRACT')
        require(reading['host_boot_id']==host_boot_id,'SMI_HOST_EPOCH')
        require(len(reading['rows'])==len(cpus) and {r['cpu'] for r in reading['rows']}==set(cpus),'SMI_CPU_COVERAGE')
        for r in reading['rows']:
            require(all(type(r[k]) is int for k in ('cpu','count','before_monotonic_ns','after_monotonic_ns')) and
                    0<=r['count']<2**32 and r['before_monotonic_ns']<=r['after_monotonic_ns'],'SMI_ROW_CONTRACT')
    require(before['online']==after['online'],'SMI_ONLINE_EPOCH')
    require(max(r['after_monotonic_ns'] for r in before['rows'])<begin and
            min(r['before_monotonic_ns'] for r in after['rows'])>end,'SMI_CAPTURE_NOT_BRACKETED')
    old={r['cpu']:r for r in before['rows']};new={r['cpu']:r for r in after['rows']}
    deltas=[]
    for cpu in cpus:
        require(new[cpu]['count']>=old[cpu]['count'],'SMI_RESET_OR_WRAP')
        deltas.append(dict(cpu=cpu,before=old[cpu]['count'],after=new[cpu]['count'],
                           observed_increment=new[cpu]['count']-old[cpu]['count']))
    return dict(status='NO_COUNTED_SMI_IN_BRACKET' if all(r['observed_increment']==0 for r in deltas)
                else 'SMI_INCREMENT_WITHOUT_PROBE_ATTRIBUTION',deltas=deltas,
                covered_monotonic_interval=[begin,end],timing_acceptance=False,
                limits=['Cumulative hardware-counter observations, not per-probe timestamps.',
                        'An increment cannot be assigned to an individual probe or subtracted.',
                        'A zero delta does not exclude other hardware stalls or establish a guest defect.',
                        'Interpretation assumes the same hardware counter epoch without reset or full 32-bit wrap.'])
