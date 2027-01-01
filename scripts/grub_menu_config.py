"""GRUB configuration bound to the boot volume and an identified UART.

The PCI profile enables I/O decoding only after matching the exact function,
identity, class and I/O BAR. It never assigns an address or enables DMA.
"""
import re


def uart_profile(value):
    """Validate inputs before inserting literals in a GRUB program."""
    kind = value['kind']
    port = value['port']
    assert type(port) is int and 0 < port <= 0xfff8 and port % 8 == 0
    if kind == 'isa-io':
        assert set(value) == {'kind', 'port'}
        assert port in (0x3f8, 0x2f8, 0x3e8, 0x2e8)
        return dict(value)
    assert kind == 'pci-io'
    assert set(value) == {'kind', 'port', 'bdf', 'vendor', 'device', 'bar',
                          'bar_value', 'bar_bytes', 'class_device', 'prog_if'}
    assert re.fullmatch(r'[0-9a-f]{2}:[0-1][0-9a-f]\.[0-7]', value['bdf'])
    for key in ('vendor', 'device', 'class_device'):
        assert type(value[key]) is int and 0 < value[key] < 0xffff
    assert value['class_device'] in (0x0700, 0x0702)
    assert type(value['prog_if']) is int and 0 <= value['prog_if'] <= 0xff
    assert type(value['bar']) is int and 0 <= value['bar'] < 6
    bar, size = value['bar_value'], value['bar_bytes']
    assert type(bar) is int and 0 < bar <= 0xffff and bar & 3 == 1
    assert type(size) is int and 8 <= size <= 0x100 and size & (size - 1) == 0
    address = bar & ~3
    assert address % size == 0 and address + size <= 0x10000
    assert address <= port and port + 8 <= address + size
    return dict(value)


def serial_config(value):
    profile = uart_profile(value)
    lines = ['function hobbyos_serial_start {',
             '  set hobbyos_pci_before=none', '  set hobbyos_pci_after=none']
    if profile['kind'] == 'pci-io':
        selector = f'-s {profile["bdf"]} -d {profile["vendor"]:04x}:{profile["device"]:04x}'
        checks = [('bar', f'BASE_ADDRESS_{profile["bar"]}', profile['bar_value']),
                  ('class', '0a.W', profile['class_device']),
                  ('progif', '09.B', profile['prog_if'])]
        for variable, register, expected in checks:
            lines += [f'  unset hobbyos_pci_{variable}',
                      f'  setpci {selector} -v hobbyos_pci_{variable} {register}',
                      f'  if test "$hobbyos_pci_{variable}" != "{expected:x}"; then',
                      f'    echo HOBBYOS_GRUB_REFUSED pci-{variable}', '    return 1', '  fi']
        lines += ['  unset hobbyos_pci_before',
                  f'  setpci {selector} -v hobbyos_pci_before COMMAND',
                  "  if ! regexp --set=1:hobbyos_pci_high --set=2:hobbyos_pci_low '^([0-9a-f]{0,3})([0-9a-f])$' \"$hobbyos_pci_before\"; then",
                  '    echo HOBBYOS_GRUB_REFUSED pci-command-read', '    return 1', '  fi',
                  '  set hobbyos_pci_expected=$hobbyos_pci_before']
        for even in range(0, 16, 2):
            lines += [f'  if test "$hobbyos_pci_low" = "{even:x}"; then',
                      f'    set hobbyos_pci_expected=${{hobbyos_pci_high}}{even + 1:x}', '  fi']
        lines += [f'  if ! setpci {selector} COMMAND=1:1; then',
                  '    echo HOBBYOS_GRUB_REFUSED pci-command-write', '    return 1', '  fi',
                  '  unset hobbyos_pci_after',
                  f'  setpci {selector} -v hobbyos_pci_after COMMAND',
                  '  if test "$hobbyos_pci_after" != "$hobbyos_pci_expected"; then',
                  '    echo HOBBYOS_GRUB_REFUSED pci-command-readback', '    return 1', '  fi']
    lines += [f'  if ! serial --port=0x{profile["port"]:x} --speed=115200 --word=8 --parity=no --stop=1 --rtscts=off; then',
              '    echo HOBBYOS_GRUB_REFUSED uart-probe', '    return 1', '  fi',
              '  return 0', '}']
    return '\n'.join(lines) + '\n'


def embedded_config(identity):
    assert re.fullmatch('[0-9a-f]{64}', identity)
    menu = identity[:16]
    # Some GRUB builds call the firmware-origin variable fw_path. Upstream uses
    # cmdpath. Neither is the standalone image's (memdisk) prefix/root.
    return f'''function hobbyos_menu_start {{
  set hobbyos_firmware_path=$fw_path
  if test -z "$hobbyos_firmware_path"; then
    set hobbyos_firmware_path=$cmdpath
  fi
  unset hobbyos_disk
  if ! regexp --set=1:hobbyos_disk '^\\(([^)]+)\\)/' "$hobbyos_firmware_path"; then
    echo HOBBYOS_GRUB_REFUSED firmware-volume
    return 1
  fi
  if ! test -f ($hobbyos_disk)/HobbyOS/menu-{menu}.id; then
    echo HOBBYOS_GRUB_REFUSED menu-on-firmware-volume
    return 1
  fi
  set root=$hobbyos_disk
  set hobbyos_menu_id={menu}
  export hobbyos_disk
  export hobbyos_menu_id
  if ! source /HobbyOS/serial.cfg; then
    echo HOBBYOS_GRUB_REFUSED uart-profile
    return 1
  fi
  if ! hobbyos_serial_start; then
    return 1
  fi
  if ! terminal_input console serial; then
    return 1
  fi
  if ! terminal_output serial; then
    return 1
  fi
  set gfxmode=auto
  if ! loadfont /HobbyOS/grub-font.pf2; then
    return 1
  fi
  if ! terminal_output gfxterm serial; then
    return 1
  fi
  set pager=0
  set lang=C
  echo HOBBYOS_GRUB_DEVICE $hobbyos_firmware_path $hobbyos_disk
  echo HOBBYOS_GRUB_PCI_COMMAND $hobbyos_pci_before $hobbyos_pci_after
  echo HOBBYOS_GRUB_READY_{menu}
  configfile /HobbyOS/grub.cfg
}}
hobbyos_menu_start
'''
