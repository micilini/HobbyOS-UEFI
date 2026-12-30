"""Check the actual coherent-DMA barriers and driver instruction inventory."""
import json
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import memory_evidence as E

WRAPPERS = '''#include "kernel/src/drivers/usb/xhci/xhci_dma.h"
void publish(volatile unsigned *payload, volatile unsigned *ownership)
{ *payload = 42; xhci_dma_write_barrier(); *ownership = 1; }
unsigned consume(volatile unsigned *ownership, volatile unsigned *payload)
{ if (!*ownership) return 0; xhci_dma_read_barrier(); return *payload; }
'''

def inspect(text):
    for name, fence in (('publish', 'mfence'), ('consume', 'lfence')):
        match = re.search(r'^\w+ <'+name+r'>:\n(.*?)(?=^\w+ <|\Z)', text, re.M | re.S)
        E.require(match is not None, 'DMA barrier wrapper absent')
        body = match[1]
        E.require(len(re.findall(r'\b'+fence+r'\b', body)) == 1,
                  'DMA native '+name+' fence absent')
        before, after = body.split(fence)
        E.require(re.search(r'\bmov\w*\b.*\(%rdi\)', before) and
                  re.search(r'\bmov\w*\b.*\(%rsi\)', after),
                  'DMA native '+name+' accesses cross the fence')
    E.require(not re.search(r'\b(?:clflush|clflushopt|clwb|wbinvd|invd)\b', text),
              'coherent DMA emitted cache maintenance')
    return {'status':'PASS','publish':'payload; MFENCE; ownership',
            'consume':'ownership; LFENCE; payload','cache_instructions':0}

def host(output):
    output.mkdir(parents=True, exist_ok=False); cases = []
    with tempfile.TemporaryDirectory(prefix='xhci-dma-codegen-') as temporary:
        root = Path(temporary)
        for part in ('kernel', 'shared'):
            shutil.copytree(E.ROOT/part, root/part,
                            ignore=shutil.ignore_patterns('*.o','*.d','*.su'))
        header = root/'kernel/src/drivers/usb/xhci/xhci_dma.h'
        original = header.read_text(); source = root/'barriers.c'; source.write_text(WRAPPERS)
        for name, instruction, expected in (('positive',None,None),
                ('publication-fence-omitted','mfence','DMA native publish fence absent'),
                ('consumption-fence-omitted','lfence','DMA native consume fence absent')):
            header.write_text(original.replace('"'+instruction+'"','"nop"') if instruction else original)
            directory = output/name; directory.mkdir(); binary = directory/'barriers.o'
            argv = ['gcc','-O2','-ffreestanding','-mgeneral-regs-only','-fno-pie',
                    '-Wall','-Wextra','-Werror','-c',str(source),'-o',str(binary)]
            compiled = subprocess.run(argv, capture_output=True)
            (directory/'build.log').write_bytes(compiled.stdout+compiled.stderr)
            E.require(compiled.returncode == 0, 'DMA codegen compilation')
            text = subprocess.check_output(['objdump','-d','--no-show-raw-insn',str(binary)], text=True)
            (directory/'disassembly.txt').write_text(text)
            try: result = inspect(text)
            except ValueError as error:
                E.require(expected and expected in str(error),'DMA codegen unrelated rejection')
                result = {'status':'REJECTED','reason':str(error)}
            else: E.require(expected is None,'DMA fence omission escaped')
            cases.append({'name':name,'argv':argv,'exit_status':compiled.returncode,
                          'binary_sha256':E.sha(binary),'result':result})
    result = {'status':'PASS','cases':cases,'native_mutations':2,
              'authority':'EMITTED_INSTRUCTIONS; NO_DEVICE_EXECUTION'}
    E.write(output/'result.json',result); return result

def candidates(evidence):
    result = {}
    for role in ('selftest','debug','production','latency','framebuffer-reference'):
        elf = evidence/'candidates'/role/'kernel.elf'
        text = subprocess.check_output(['objdump','-d','--no-show-raw-insn',str(elf)], text=True)
        functions = re.findall(r'^\w+ <(xhci_[\w.]+)>:\n(.*?)(?=^\w+ <|\Z)',text,re.M|re.S)
        E.require(any(name=='xhci_init' for name,_ in functions) and
                  any(name=='xhci_process_events' for name,_ in functions),'DMA actual driver functions absent')
        for name, body in functions:
            E.require(not re.search(r'\b(?:clflush|clflushopt|clwb|wbinvd|invd)\b',body),
                      'actual xHCI driver emitted cache maintenance: '+name)
        result[role] = {'status':'PASS','elf_sha256':E.sha(elf),'functions':len(functions),
                        'cache_instructions':0}
    return result
