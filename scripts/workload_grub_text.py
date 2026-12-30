"""Keep bounded pre-command UART bytes separate from strict proof text.

The original capture remains the transport/CRC authority. A resumed GRUB may
receive a few opaque UART bytes before the first transmitted editor command.
Only that recorded interval may contain non-ASCII bytes; every byte after it,
including the fresh correlated GRUB response and complete UEFI/kernel boot,
must still decode strictly. Legacy ASCII captures are returned unchanged.
"""
import hashlib
import re

from serial_workload_control import require


def decode(data, control, source_id):
    try:
        return data.decode('ascii', errors='strict'), None
    except UnicodeDecodeError:
        pass
    grub = control.get('grub', {})
    operations = grub.get('operations', [])
    require(grub.get('confirmed') is True and grub.get('resume') is True and
            operations and operations[0]['phase'] == 'EDITOR' and
            operations[0]['tx_hex'] == '63150d', 'PRELUDE_RESUMED_EDITOR')
    first = operations[0]
    offset = first['rx_offset']
    require(type(offset) is int and 0 < offset <= 16 and
            0 < first['tx_start_ns'] <= first['tx_end_ns'], 'PRELUDE_BOUNDED_INTERVAL')
    prefix, suffix = data[:offset], data[offset:]
    require(len(prefix) == offset and all(b == 0 or b >= 128 for b in prefix),
            'PRELUDE_OPAQUE_BYTES_ONLY')
    text = suffix.decode('ascii', errors='strict')
    identify = [x for x in operations if x['phase'] == 'IDENTIFY']
    select = [x for x in operations if x['phase'] == 'SELECT']
    require(len(identify) == len(select) == 1, 'PRELUDE_GRUB_OPERATIONS')
    request = re.fullmatch(rb'echo HOBBYOS_GRUB_SESSION ([0-9a-f]{32}) \$hobbyos_menu_id\r',
                           bytes.fromhex(identify[0]['tx_hex']))
    require(request is not None and int(request[1], 16) != 0, 'PRELUDE_FRESH_REQUEST')
    nonce = request[1]
    menu, role = grub['identity'].encode(), grub['role'].encode()
    require(re.fullmatch(rb'[0-9a-f]{16}', menu) and
            role in (b'c3', b'current', b'prebalance', b'postbalance') and
            bytes.fromhex(select[0]['tx_hex']) == b'hobbyos_' + role + b' ' + nonce + b'\r',
            'PRELUDE_SELECT_BINDING')
    sessions = list(re.finditer(rb'(?:^|\n)\r?(HOBBYOS_GRUB_SESSION [^\r\n]+)', data))
    boots = list(re.finditer(rb'(?:^|\n)\r?(HOBBYOS_GRUB_BOOT [^\r\n]+)', data))
    require(len(sessions) == len(boots) == 1 and
            sessions[0][1] == b'HOBBYOS_GRUB_SESSION ' + nonce + b' ' + menu and
            boots[0][1] == b'HOBBYOS_GRUB_BOOT ' + nonce + b' ' + role + b' ' + source_id.encode(),
            'PRELUDE_CORRELATED_GRUB')
    banner = b'HobbyOS Started (UEFI Bootloader)'
    require(data.count(banner) == 1 and
            offset <= identify[0]['rx_offset'] <= sessions[0].start() < select[0]['rx_offset'] <=
            boots[0].start() < data.index(banner) and
            first['tx_end_ns'] <= identify[0]['tx_start_ns'] <= identify[0]['tx_end_ns'] <=
            select[0]['tx_start_ns'] <= select[0]['tx_end_ns'], 'PRELUDE_BOOT_BOUNDARY')
    metadata = dict(profile='opaque-pre-editor-v1', bytes=offset, hex=prefix.hex(),
                    sha256=hashlib.sha256(prefix).hexdigest(), raw_preserved=True,
                    strict_ascii_from=offset, correlated_grub_nonce=nonce.decode())
    return prefix.decode('ascii', errors='backslashreplace') + text, metadata
