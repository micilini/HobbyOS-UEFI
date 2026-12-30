"""Offline Linux kbuffer decoder for retained 4 KiB little-endian raw pages.

libtraceevent decodes the timestamps. Structural validation runs before its C
parser. Event layouts come from the captured format files, never guessed IDs.
No timestamp is converted to time or aligned to a different physical CPU.
"""
import ctypes as C
import gzip
from functools import lru_cache
from pathlib import Path
import re
import struct
from irq_host_trace_events import require

LIB = C.CDLL("libtraceevent.so.1")
for name, result, arguments in (
    ("kbuffer_alloc", C.c_void_p, [C.c_int, C.c_int]),
    ("kbuffer_free", None, [C.c_void_p]),
    ("kbuffer_load_subbuffer", C.c_int, [C.c_void_p, C.c_void_p]),
    ("kbuffer_read_event", C.c_void_p, [C.c_void_p, C.POINTER(C.c_ulonglong)]),
    ("kbuffer_next_event", C.c_void_p, [C.c_void_p, C.POINTER(C.c_ulonglong)]),
    ("kbuffer_event_size", C.c_int, [C.c_void_p]),
    ("kbuffer_curr_offset", C.c_int, [C.c_void_p]),
    ("kbuffer_missed_events", C.c_int, [C.c_void_p])):
    fn = getattr(LIB, name); fn.restype = result; fn.argtypes = arguments


def validate_page(page):
    require(len(page) == 4096, "TRUNCATED_BINARY_PAGE")
    flags = struct.unpack_from('<Q', page, 8)[0]
    require(not flags & (3 << 30), "BINARY_LOST_EVENTS")
    require(flags >> 27 == 0, "UNSUPPORTED_BINARY_PAGE_FLAGS")
    end = 16 + flags
    require(16 <= end <= 4096 and end % 4 == 0, "INVALID_BINARY_COMMIT")
    index = 16
    count = 0
    while index < end:
        require(index + 4 <= end, "TRUNCATED_BINARY_RECORD")
        kind = struct.unpack_from('<I', page, index)[0] & 31
        index += 4
        if kind in (0, 29, 30, 31):
            require(index + 4 <= end, "TRUNCATED_BINARY_RECORD")
            word = struct.unpack_from('<I', page, index)[0]
            length = (word + 3) & ~3 if kind == 0 else word if kind == 29 else 4
            require(length >= 4, "INVALID_BINARY_RECORD_LENGTH")
        else:
            length = kind * 4
        require(index + length <= end, "BINARY_RECORD_OUTSIDE_COMMIT")
        index += length
        count += kind < 29
    require(index == end, "BINARY_PAGE_TAIL")
    return count


def pages(path):
    opener = gzip.open if str(path).endswith('.gz') else open
    with opener(path, 'rb') as stream:
        while page := stream.read(4096):
            yield page


def payloads(path):
    handle = LIB.kbuffer_alloc(1, 1)  # 64-bit long, little endian; exact host ABI.
    require(handle, "KBUFFER_ALLOCATION")
    last = -1
    try:
        for page_number, page in enumerate(pages(path)):
            expected = validate_page(page)
            if not expected:
                continue
            memory = C.create_string_buffer(page)
            require(LIB.kbuffer_load_subbuffer(handle, memory) == 0, "KBUFFER_LOAD")
            require(LIB.kbuffer_missed_events(handle) == 0, "KBUFFER_LOST_EVENTS")
            timestamp = C.c_ulonglong()
            pointer = LIB.kbuffer_read_event(handle, C.byref(timestamp))
            count = 0
            while pointer:
                size = LIB.kbuffer_event_size(handle)
                offset = pointer - C.addressof(memory)
                require(16 <= offset and 8 <= size and offset + size <= 4096, "KBUFFER_EVENT_BOUNDS")
                require(timestamp.value > last, "DUPLICATE_OR_REVERSED_CPU_EVENT")
                last = timestamp.value
                yield last, page_number*4096+offset, page[offset:offset+size]
                count += 1
                pointer = LIB.kbuffer_next_event(handle, C.byref(timestamp))
            require(count == expected, "BINARY_RECORD_COUNT_DISAGREES")
    finally:
        LIB.kbuffer_free(handle)


def formats(root):
    result = {}
    for path in sorted(Path(root).glob('*/*/format')):
        text = path.read_text()
        kind = re.search(r'^name: (\w+)$', text, re.M)[1]
        number = int(re.search(r'^ID: (\d+)$', text, re.M)[1])
        require(number not in result, "DUPLICATE_EVENT_FORMAT")
        fields = []
        for declaration, offset, size, signed in re.findall(
                r'field:(.*?);\s*offset:(\d+);\s*size:(\d+);\s*signed:(\d+);', text):
            name = declaration.split()[-1]
            if '[' in name or '__data_loc' in declaration:
                continue  # Retained in raw bytes; unrelated task names are not exported.
            require(not name.startswith('__data_loc'), "UNSUPPORTED_DYNAMIC_FIELD")
            fields.append((name, int(offset), int(size), bool(int(signed))))
        result[number] = kind, fields, text
    require(result, "MISSING_BINARY_FORMATS")
    return result


@lru_cache(maxsize=32)
def exit_reasons(text):
    symbolic = text.split(' : __print_symbolic', 1)[0]
    return {int(a):b for a,b in re.findall(r'\{ (\d+), "([A-Z_0-9]+)" \}', symbolic)}


def decode(timestamp, offset, data, cpu, layouts):
    number = struct.unpack_from('<H', data)[0]
    require(number in layouts, "UNDECLARED_BINARY_EVENT")
    kind, layout, text = layouts[number]
    values = {}
    for name, pos, size, signed in layout:
        require(size in (1, 2, 4, 8) and pos + size <= len(data), "BINARY_FIELD_BOUNDS")
        values[name] = int.from_bytes(data[pos:pos+size], 'little', signed=signed)
    event = dict(kind=kind, tsc=timestamp, cpu=cpu, pid=values['common_pid'],
                 raw_offset=offset, line=f'{cpu}:{offset}', fields=values)
    if kind.startswith('kvm_') and 'vcpu_id' in values:
        event['vcpu'] = values['vcpu_id']
    if kind == 'kvm_write_tsc_offset':
        event.update(previous=values['previous_tsc_offset'], next=values['next_tsc_offset'])
    elif kind == 'kvm_exit':
        require(values['isa'] == 1, "UNSUPPORTED_KVM_ISA")
        reasons = exit_reasons(text)
        reason = values['exit_reason']
        event['reason'] = reasons.get(reason & 65535, str(reason & 65535))
        if reason & 0x80000000:event['reason'] += ' FAILED_VMENTRY'
        require(reason & ~0x8000ffff == 0, "UNKNOWN_KVM_EXIT_FLAGS")
    elif kind == 'sched_switch':
        state = values['prev_state']
        event.update(prev=values['prev_pid'], next=values['next_pid'],
                     state={0:'R',1:'S',2:'D',128:'I'}.get(state, str(state)))
        require(event['pid'] == event['prev'], "SCHED_SWITCH_CONTEXT")
    elif kind in ('sched_wakeup', 'sched_waking'):
        event.update(target=values['pid'], target_cpu=values['target_cpu'])
    elif kind == 'sched_process_fork':
        event.update(parent=values['parent_pid'], child=values['child_pid'])
        require(event['pid'] == event['parent'], "FORK_PARENT_CONTEXT")
    elif kind in ('sched_process_exit','sched_process_free'):
        event['target'] = values['pid']
    elif kind == 'sys_enter_ioctl':
        event.update(fd=values['fd'], cmd=values['cmd'], arg=values['arg'])
    return event


def records(path, cpu, layouts):
    for timestamp, offset, data in payloads(path):
        yield decode(timestamp, offset, data, cpu, layouts)
