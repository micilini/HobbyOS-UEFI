#!/usr/bin/env python3
"""Run the unmodified legacy reset bridge in a private Q35 test ROM.

No disk, EFI loader, production kernel or physical firmware. The ROM calls
the actual 64-bit stage and enter symbols. A 16-bit verifier checks the CPU,
marks its arrival, resets Q35 and confirms that a new POST occurred.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import resource
import shutil
import subprocess

HERE = Path(__file__).resolve()
BRIDGE = 'kernel/src/power/legacy_reset_entry.S'
LAYOUT = '''
ENTRY(boot)
SECTIONS {
    . = 0xf0000;
    .rom : { *(.boot) *(.text) *(.rodata) }
    . = 0xffff0;
    .vector : { *(.vector) }
    /DISCARD/ : { *(.note*) *(.comment) }
}
'''

# Hardware reset and the last far jump share the reset vector. RAM holds the
# phase across a Q35 reset. The negative control resets before entering the
# bridge, testing that a guest RESET event alone cannot pass this check.
ROM = r'''
.section .boot,"ax",@progbits
.code16
.globl boot
boot:
    cmpl $0x6442494f,0x500
    je entered
    cmpl $0x1642494f,0x500
    je returned
    cmpl $0,0x500
    jne failure
    cli
    cld
    @START@
    lgdtl %cs:(gdtr-boot)
    movl %cr0,%eax
    andl $0x9fffffff,%eax
    orl $1,%eax
    movl %eax,%cr0
    ljmpl $8,$flat

entered:
    movw %cs,%ax
    cmpw $0xf000,%ax
    jne failure
    movw %ss,%ax
    cmpw $(TARGET >> 4),%ax
    jne failure
    cmpw $4096,%sp
    jne failure
    movw %ds,%ax
    movw %es,%bx
    orw %bx,%ax
    movw %fs,%bx
    orw %bx,%ax
    movw %gs,%bx
    orw %bx,%ax
    jne failure
    movl %cr0,%eax
    cmpl $0x60000010,%eax
    jne failure
    movl %cr3,%eax
    movl %cr4,%ebx
    orl %ebx,%eax
    jne failure
    movl $0xc0000080,%ecx
    rdmsr
    testl $0xd01,%eax
    jnz failure
    sidtl 0x510
    cmpw $1023,0x510
    jne failure
    cmpl $0,0x512
    jne failure
    cmpw $0,0x472
    jne failure
    movb $0x8f,%al
    outb %al,$0x70
    inb $0x71,%al
    testb %al,%al
    jnz failure
    @REAL16@
    movl $0x1642494f,0x500
    movw $0xcf9,%dx
    movb $2,%al
    outb %al,%dx
    movb $6,%al
    outb %al,%dx
1:  hlt
    jmp 1b

returned:
    movw %ss,%ax
    testw %ax,%ax
    jnz failure
    @POST@
    movl $0x15,%eax
    outl %eax,$0xf4
failure:
    @REJECT@
    movl $0x17,%eax
    outl %eax,$0xf4
    cli
1:  hlt
    jmp 1b

.balign 8
gdt:
    .quad 0
    .quad 0x00cf9b000000ffff
    .quad 0x00cf93000000ffff
    .quad 0x00af9b000000ffff
gdtr:
    .short gdtr-gdt-1
    .long gdt
.code32
flat:
    movw $0x10,%ax
    movw %ax,%ds
    movw %ax,%es
    movw %ax,%ss
    xorl %eax,%eax
    movl $0x1000,%edi
    movl $(7 * 1024),%ecx
    rep stosl
    /* A writable setup mapping and a second CR3 with only ROM and the
     * executable stage. No stack or page-zero mapping in that second CR3. */
    movl $0x2003,0x1000
    movl $0x3003,0x2000
    movl $0x83,0x3000
    movl $0x5003,0x4000
    movl $0x6003,0x5000
    movl $0x7003,0x6000
    movl $(TARGET + 1), 0x7000 + ((TARGET >> 12) * 8)
    movl $0xf0001,%eax
    movl $0x7780,%edi
    movl $16,%ecx
1:  movl %eax,(%edi)
    addl $4096,%eax
    addl $8,%edi
    loop 1b
    movl $0x20,%eax
    movl %eax,%cr4
    movl $0x1000,%eax
    movl %eax,%cr3
    movl $0xc0000080,%ecx
    rdmsr
    orl $0x901,%eax
    wrmsr
    movl %cr0,%eax
    orl $0x80010000,%eax
    movl %eax,%cr0
    ljmpl $0x18,$long_mode

.code64
long_mode:
    movl $0x70000,%esp
    movl $TARGET,%edi
    movl $4096,%esi
    movl %edi,%edx
    call legacy_reset_stage
    testq %rax,%rax
    jz stage_failed
    cmpq $4096,%rax
    ja stage_failed
    movw $0x1234,0x472
    movb $0x8f,%al
    outb %al,$0x70
    movb $0x0a,%al
    outb %al,$0x71
    inb $0x71,%al
    cmpb $0x0a,%al
    jne stage_failed
    movl $0x6442494f,0x500
    @STAGED64@
#if FAKE_RESET
    movw $0xcf9,%dx
    movb $2,%al
    outb %al,%dx
    movb $6,%al
    outb %al,%dx
1:  hlt
    jmp 1b
#else
    movl $0x4000,%edi
    movl $TARGET,%esi
    call legacy_reset_enter
#endif
stage_failed:
    @STAGEERROR@
    movl $0x18,%eax
    outl %eax,$0xf4
    ud2

.section .vector,"ax",@progbits
.code16
    ljmp $0xf000,$0
    .fill 11,1,0xff
.section .note.GNU-stack,"",@progbits
'''


def check(value, message):
    if not value:
        raise RuntimeError(message)


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def save(path, obj):
    path.write_text(json.dumps(obj, sort_keys=True, indent=2)+'\n')


def make_rom():
    def emit(match):
        return '\n    '.join('movb $%d,%%al\n    outb %%al,$0xe9' % v
                              for v in (match[1]+'\n').encode('ascii'))
    return re.sub(r'@([A-Z0-9]+)@', emit, ROM)


def build(out, target, fake):
    commands = [
        ['gcc', '-m64', '-c', '-ffreestanding', '-fno-pie', '-o', 'rom.o', 'rom.S',
         f'-DTARGET={target:#x}', f'-DFAKE_RESET={int(fake)}'],
        ['ld', '-m', 'elf_x86_64', '-T', 'rom.ld', '-o', 'rom.elf', 'rom.o', '../bridge.o'],
        ['objcopy', '-O', 'binary', 'rom.elf', 'rom.bin'],
    ]
    save(out/'build.json', commands)
    for argv in commands:
        subprocess.run(argv, cwd=out, check=True, timeout=10)
    image = (out/'rom.bin').read_bytes()
    check(len(image) == 65536 and image[-16:-11] == b'\xea\0\0\0\xf0', 'bad ROM vector')


def run(out, accel, fake):
    argv = ['qemu-system-x86_64', '-nodefaults', '-no-user-config', '-display', 'none',
            '-machine', 'q35,i8042=off,accel='+accel,
            '-cpu', 'host' if accel == 'kvm' else 'max', '-m', '16M', '-smp', '1',
            '-net', 'none', '-bios', 'rom.bin', '-monitor', 'none', '-serial', 'none',
            '-debugcon', 'file:stages.log', '-device', 'isa-debug-exit,iobase=0xf4,iosize=4',
            '-trace', 'enable=memory_region_ops_write,file=ports.log', '-S', '-qmp', 'stdio']
    save(out/'launch.json', argv)
    requests = b''.join(json.dumps({'execute': op}).encode()+b'\n'
                        for op in ('qmp_capabilities', 'query-kvm', 'cont'))
    (out/'requests.jsonl').write_bytes(requests)
    with (out/'qmp.jsonl').open('wb') as wire, (out/'stderr.log').open('wb') as err:
        proc = subprocess.run(argv, input=requests, cwd=out, timeout=10,
                              stdout=wire, stderr=err)
    events = [json.loads(line) for line in (out/'qmp.jsonl').read_text().splitlines()]
    returns = [e['return'] for e in events if 'return' in e]
    resets = [e['data'] for e in events if e.get('event') == 'RESET']
    check(len(returns) == 3 and returns[1]['enabled'] == (accel == 'kvm') and
          all('error' not in e for e in events), 'missing acceleration or QMP reply')
    check(resets == [dict(guest=True, reason='guest-reset')], 'unexpected reset events')
    markers = (out/'stages.log').read_bytes()
    want = b'START\nSTAGED64\n' + (b'REJECT\n' if fake else b'REAL16\nPOST\n')
    check(markers == want and proc.returncode == (47 if fake else 43),
          f'wrong transition evidence: {markers!r}, exit {proc.returncode}')
    # Tie the marker bytes to the actual guest CF9 pulse, not just two files.
    prefix = b'START\nSTAGED64\n' + (b'' if fake else b'REAL16\n')
    trace, pulses = bytearray(), []
    for line in (out/'ports.log').read_text().splitlines():
        if ' addr 0xe9 ' not in line and ' addr 0xcf9 ' not in line:
            continue
        match = re.search(r"cpu 0 mr 0x[0-9a-f]+ addr 0x(e9|cf9) value 0x([0-9a-f]+) "
                          r"size 1 name '([^']+)'$", line)
        check(match, 'unexpected I/O width or source')
        if match[1] == 'e9':
            trace.append(int(match[2], 16))
        else:
            check(match[3] == 'lpc-reset-control' and trace == prefix, 'out-of-order reset')
            pulses.append(int(match[2], 16))
    check(trace == want and pulses == [2,6], 'incomplete I/O evidence')
    return dict(markers=markers.decode().splitlines(), resets=resets, pulses=pulses,
                exit=proc.returncode, files={p.name:sha(p) for p in out.iterdir()})


def suite(args, receipt):
    out = args.output
    source = args.source/BRIDGE
    tools = [HERE, source] + [Path(shutil.which(p)).resolve()
                              for p in ('gcc', 'ld', 'objcopy', 'qemu-system-x86_64')]
    receipt['inputs'] = {p.name:sha(p) for p in tools}
    shutil.copyfile(source, out/source.name)
    check(sha(out/source.name) == receipt['inputs'][source.name], 'bridge source drift')
    cmd = ['gcc', '-m64', '-ffreestanding', '-fno-pie', '-c', source.name, '-o', 'bridge.o']
    save(out/'bridge-build.json', cmd)
    subprocess.run(cmd, cwd=out, timeout=10, check=True)
    receipt['bridge_object'] = sha(out/'bridge.o')
    for accel in (['kvm','tcg'] if args.accel == 'both' else [args.accel]):
        for label, target, fake in [('low',0x8000,False), ('high',0x9f000,False),
                                    ('reset-only',0x9f000,True)]:
            folder = out/(accel+'-'+label)
            folder.mkdir()
            (folder/'rom.ld').write_text(LAYOUT)
            (folder/'rom.S').write_text(make_rom())
            receipt['pending'] = folder.name
            build(folder, target, fake)
            result = run(folder, accel, fake)
            receipt['rows'].append(dict(accel=accel, target=target, negative=fake, **result))
            receipt.pop('pending')
    check(receipt['inputs'] == {p.name:sha(p) for p in tools} and
          receipt['bridge_object'] == sha(out/'bridge.o'), 'inputs changed during run')


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--source', type=Path, default=HERE.parent.parent)
    parser.add_argument('--accel', choices=('kvm','tcg','both'), default='both')
    args = parser.parse_args()
    args.source = args.source.resolve(strict=True)
    args.output = args.output.resolve()
    os.umask(0o077)
    resource.setrlimit(resource.RLIMIT_FSIZE, (4 << 20, 4 << 20))
    args.output.mkdir(parents=True)
    receipt = dict(scope='assembly-only', kernel=False, hardware=False, rows=[])
    try:
        suite(args, receipt)
    except Exception as exc:
        save(args.output/'refusal.json', dict(**receipt, status='REFUSED', error=str(exc)))
        raise
    receipt['status'] = 'PASS_LEGACY_RESET_BRIDGE'
    save(args.output/'receipt.json', receipt)
    print(receipt['status'], sha(args.output/'receipt.json'))


if __name__ == '__main__':
    main()
