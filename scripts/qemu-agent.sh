#!/usr/bin/env bash
set -euo pipefail
act=${1:?action required}; root=$(cd "$(dirname "$0")/.." && pwd); cd "$root"
r=${QEMU_RUNTIME:-.qemu}; pidf=$r/qemu.pid; sock=$r/hmp.sock; qmpsock=$r/qmp.sock; envf=$r/launch.env
gdbsock=${QEMU_GDB_SOCKET:-$r/gdb.sock}
serial=$r/qemu-serial.log; debug=$r/qemu-debugcon.log; trace=$r/qemu-trace.log
hmp=(python3 scripts/qemu_hmp.py --socket "$sock")
live(){
  # ps renders non-ASCII paths differently under LC_ALL=C. Match both
  # complete arguments in the original, NUL-delimited process image.
  local p index monitor=0 pidfile=0
  local -a args
  [[ -f $pidf ]] && p=$(cat "$pidf") && [[ $p =~ ^[1-9][0-9]*$ ]] || return 1
  mapfile -d '' -t args 2>/dev/null < "/proc/$p/cmdline" || return 1
  for ((index=1; index<${#args[@]}; ++index)); do
    case ${args[index-1]} in
      -monitor) [[ ${args[index]} == "unix:$sock,server=on,wait=off" ]] && monitor=1 ;;
      -pidfile) [[ ${args[index]} == "$pidf" ]] && pidfile=1 ;;
    esac
  done
  ((monitor && pidfile))
}
reject_unmatched(){
  local p
  if [[ -f $pidf ]] && p=$(cat "$pidf") && [[ $p =~ ^[1-9][0-9]*$ && -d /proc/$p ]]; then
    echo 'Unmatched process in QEMU PID file. Preserving runtime.' >&2
    exit 1
  fi
}
show_paths(){ echo "PID file: $pidf"; echo "HMP socket: $sock"; echo "QMP socket: $qmpsock"; echo "serial: $serial"; echo "debugcon: $debug"; echo "trace: $trace"; }
case $act in
 start)
  socket_paths=(hmp "$sock" qmp "$qmpsock" gdb "$gdbsock")
  [[ -z ${QEMU_SERIAL_SOCKET:-} ]] || socket_paths+=(serial "$QEMU_SERIAL_SOCKET")
  if [[ -n ${QEMU_SERIAL_SECOND_SOCKET:-} ]]; then
    [[ -n ${QEMU_SERIAL_SOCKET:-} && "$QEMU_SERIAL_SECOND_SOCKET" != "$QEMU_SERIAL_SOCKET" ]] || {
      echo 'Second UART requires two distinct serial sockets' >&2; exit 2; }
    socket_paths+=(serial "$QEMU_SERIAL_SECOND_SOCKET")
  fi
  python3 -B scripts/qemu-socket-paths.py "${socket_paths[@]}"
  mkdir -p backups
  # A shared launch lease only reads an existing lock file. The file may
  # have been created by privileged physical-image maintenance.
  if [[ -e backups/.artifact-maintenance.lock ]]; then
    exec {artifact_lock}<backups/.artifact-maintenance.lock
  else
    exec {artifact_lock}>backups/.artifact-maintenance.lock
  fi
  flock -s -n "$artifact_lock" || { echo 'Artifact maintenance owns the launch boundary' >&2; exit 1; }
  case ${QEMU_FAULT_TRACE:-0} in
    0) fault_args=(-d guest_errors) ;;
    1) fault_args=(-no-reboot -d guest_errors,int,cpu_reset) ;;
    *) echo 'QEMU_FAULT_TRACE must be 0 or 1' >&2; exit 2 ;;
  esac
  case ${QEMU_PRESERVE_RESET:-0} in
    0) ;;
    1) [[ ${QEMU_FAULT_TRACE:-0} == 1 && ${QEMU_CLOCK_PROFILE:-normal} == native-tsc ]] || { echo 'Reset preservation requires the native clock diagnostic'; exit 2; }
       fault_args+=(-no-shutdown) ;;
    *) echo 'QEMU_PRESERVE_RESET must be 0 or 1'; exit 2 ;;
  esac
  if [[ ${TIMER_BASES_CONTRACT:-} == per-cpu-timers ]]; then
    [[ -n ${TIMER_GUEST_PROCESSES:-} && -d $TIMER_GUEST_PROCESSES ]] || {
      echo 'Per-CPU timer validation requires a live process receipt directory' >&2; exit 2;
    }
  fi
  SCOPE=qemu scripts/check-deps.sh
  mkdir -p "$r"; live && { echo 'QEMU agent already active' >&2; exit 1; }
  reject_unmatched
  [[ -f $pidf ]] && rm -f "$pidf"; [[ -S $sock ]] && rm -f "$sock"; [[ -S $qmpsock ]] && rm -f "$qmpsock"; [[ -S $gdbsock ]] && rm -f "$gdbsock"
  [[ ${SMP:-1} =~ ^[1-9][0-9]*$ ]] || { echo 'SMP must be a positive integer' >&2; exit 2; }
  machine=${MACHINE:-q35}; [[ $machine == q35 || $machine == pc ]] || { echo 'MACHINE must be q35 or pc' >&2; exit 2; }
  accel=${ACCEL:-auto}; if [[ $accel == auto ]]; then if [[ -e /dev/kvm && -r /dev/kvm && -w /dev/kvm ]]; then accel=kvm; else accel=tcg; fi; echo "ACCEL=auto selected $accel"; fi
  [[ $accel == tcg || $accel == kvm ]] || { echo 'ACCEL must be auto, kvm, or tcg' >&2; exit 2; }
  [[ $accel != kvm || (-e /dev/kvm && -r /dev/kvm && -w /dev/kvm) ]] || { echo 'ACCEL=kvm requested but /dev/kvm is unavailable' >&2; exit 1; }
  qemu=${QEMU:-qemu-system-x86_64}; cpu=max; [[ $accel == kvm ]] && cpu=host
  case ${QEMU_CONTROL_PROFILE:-normal} in
    normal) ;;
    nx-disabled)
      [[ $machine == q35 && $accel == tcg && ${SMP:-1} == 4 ]] || { echo 'nx-disabled requires Q35/TCG/SMP4' >&2; exit 2; }
      cpu=max,-nx ;;
    xapic)
      [[ $machine == q35 && $accel == kvm && ${SMP:-4} == 4 ]] || { echo 'xapic requires Q35/KVM/SMP4' >&2; exit 2; }
      cpu=host,-x2apic ;;
    *) echo 'Unsupported control profile' >&2; exit 2 ;;
  esac
  source scripts/qemu-ram-profile.sh
  configure_ram_profile 1
  case ${QEMU_CACHE_PROFILE:-normal} in
    normal) ;;
    clflush|no-lines)
      [[ $machine == q35 && $accel == tcg && ${SMP:-1} == 4 && ${QEMU_CONTROL_PROFILE:-normal} == normal && ${QEMU_RAM_PROFILE:-normal} == normal && ${QEMU_DEVICE_PROFILE:-direct} == direct ]] || { echo 'Cache masks require Q35/TCG/SMP4 ordinary layout' >&2; exit 2; }
      cpu=max,-clflushopt
      [[ $QEMU_CACHE_PROFILE != no-lines ]] || cpu=max,-clflushopt,-clflush ;;
    *) echo 'Unsupported cache capability profile' >&2; exit 2 ;;
  esac
  case ${QEMU_CLOCK_PROFILE:-normal} in
    normal) ;;
    capacity-native-tsc)
      [[ $machine == q35 && $accel == kvm && ${MEM:-} == 16384M &&
         ${SMP:-1} == 24 && ${QEMU_CAPACITY_RAM:-} == demand &&
         ${QEMU_CONTROL_PROFILE:-normal} == normal && ${QEMU_CACHE_PROFILE:-normal} == normal &&
         ${QEMU_RAM_PROFILE:-normal} == normal && ${QEMU_DEVICE_PROFILE:-direct} == direct &&
         ${QEMU_CAPACITY_SMT:-0} == 0 && ${QEMU_TOPOLOGY_PROFILE:-normal} == normal ]] || {
        echo 'Capacity clock profile requires Q35/KVM/16384M/SMP24 with demand RAM' >&2; exit 2;
      }
      cpu=host,migratable=off,+invtsc ;;
    native-tsc|native-hpet|kvm-clock|hpet-clock)
      [[ $machine == q35 && $accel == kvm && ${MEM:-2G} == 2G &&
         ${QEMU_CONTROL_PROFILE:-normal} == normal && ${QEMU_CACHE_PROFILE:-normal} == normal &&
         ${QEMU_RAM_PROFILE:-normal} == normal && ${QEMU_DEVICE_PROFILE:-direct} == direct ]] || {
        echo 'Clock capability roles require Q35/KVM/2G with ordinary topology' >&2; exit 2;
      }
      case $QEMU_CLOCK_PROFILE in
        native-tsc) cpu=host,migratable=off,+invtsc ;;
        native-hpet) cpu=host,migratable=off,+invtsc,-kvmclock ;;
        kvm-clock) cpu=host,-invtsc ;;
        hpet-clock) cpu=host,-invtsc,-kvmclock ;;
      esac ;;
    *) echo 'Unsupported clock capability profile' >&2; exit 2 ;;
  esac
  smp_geometry="${SMP:-1},sockets=1,cores=${SMP:-1},threads=1"
  if [[ ${QEMU_CAPACITY_SMT:-0} == 1 ]]; then
    [[ $machine == q35 && ${QEMU_TOPOLOGY_PROFILE:-normal} == normal &&
        ${SMP:-1} =~ ^[1-9][0-9]*$ ]] || exit 2
    (( SMP % 4 == 0 )) || exit 2
    smp_geometry="$SMP,sockets=2,cores=$((SMP / 4)),threads=2"
  fi
  if [[ ${QEMU_TOPOLOGY_PROFILE:-normal} != normal ]]; then
    [[ ${CPU_TOPOLOGY_CONTRACT:-} == descriptive-cpu-topology && $machine == q35 &&
       ${MEM:-2G} == 2G && ${QEMU_CONTROL_PROFILE:-normal} == normal &&
       ${QEMU_CACHE_PROFILE:-normal} == normal && ${QEMU_CLOCK_PROFILE:-normal} == normal &&
       ${QEMU_RAM_PROFILE:-normal} == normal && ${QEMU_DEVICE_PROFILE:-direct} == direct &&
       -z ${IRQ_DIAGNOSTIC_RAM_PREALLOC:-} && -z ${IRQ_DIAGNOSTIC_EXIT_TRACE:-} ]] || {
      echo 'Topology roles require their explicit Q35/2G descriptive contract' >&2; exit 2;
    }
    topology_parameters=$(python3 -B scripts/cpu_topology_profiles.py "$QEMU_TOPOLOGY_PROFILE" "$accel" "$SMP")
    mapfile -t topology_values <<<"$topology_parameters"
    [[ ${#topology_values[@]} == 2 ]] || exit 2
    cpu=${topology_values[0]}; smp_geometry=${topology_values[1]}
  fi
  diagnostic_ram=()
  if [[ -n ${IRQ_DIAGNOSTIC_RAM_PREALLOC:-} ]]; then
    [[ ${IRQ_DIAGNOSTIC_RAM_CONTRACT:-} == anonymous-ram-preallocation-v1 &&
       $machine_arg == q35 && $accel == kvm && ${SMP:-1} == 8 && ${MEM:-2G} == 2G &&
       ${QEMU_CONTROL_PROFILE:-normal} == normal && ${QEMU_DEVICE_PROFILE:-direct} == direct &&
       ( $IRQ_DIAGNOSTIC_RAM_PREALLOC == off || $IRQ_DIAGNOSTIC_RAM_PREALLOC == on ) ]] || {
      echo 'Diagnostic RAM backend requires its explicit Q35/KVM/SMP8/2G contract' >&2; exit 2;
    }
    diagnostic_ram=(-object "memory-backend-ram,id=diagnostic.ram,size=2G,prealloc=$IRQ_DIAGNOSTIC_RAM_PREALLOC")
    machine_arg=q35,memory-backend=diagnostic.ram
  fi
  # Opt in to demand-backed RAM for large capacity tests. Keep ordinary
  # and IRQ diagnostic launches unchanged. The harness monitors host RAM.
  if [[ ${QEMU_CAPACITY_RAM:-} == demand ]]; then
    [[ $machine_arg == q35 && ${MEM:-} =~ ^[1-9][0-9]*M$ &&
       ${#diagnostic_ram[@]} == 0 ]] || exit 2
    diagnostic_ram=(-object "memory-backend-ram,id=capacity.ram,size=$MEM,prealloc=off,reserve=off")
    machine_arg=q35,memory-backend=capacity.ram
  fi
  numa_args=()
  if [[ ${QEMU_NUMA_PROFILE:-normal} != normal ]]; then
    [[ ${NUMA_CONTRACT:-} == discovery-v1 && $machine_arg == q35 &&
       ${#diagnostic_ram[@]} == 0 && ${QEMU_CAPACITY_SMT:-0} == 0 &&
       ${QEMU_TOPOLOGY_PROFILE:-normal} == normal && ${QEMU_CLOCK_PROFILE:-normal} == normal &&
       ${QEMU_CONTROL_PROFILE:-normal} == normal && ${QEMU_CACHE_PROFILE:-normal} == normal &&
       ${QEMU_DEVICE_PROFILE:-direct} == direct ]] || {
      echo 'NUMA requires its explicit discovery profile and ordinary Q35 layout' >&2; exit 2;
    }
    numa_parameters=$(python3 -B scripts/numa_profiles.py "$QEMU_NUMA_PROFILE" "${SMP:-1}" "${MEM:-2G}")
    if [[ -n $numa_parameters ]]; then mapfile -t numa_args <<<"$numa_parameters"; fi
    smp_geometry=$(python3 -B scripts/numa_profiles.py geometry "$QEMU_NUMA_PROFILE")
    machine_arg=$(python3 -B scripts/numa_profiles.py machine "$QEMU_NUMA_PROFILE")
  fi
  # An explicit keyboard control can exclude the emulated PS/2 fallback.
  # Keep every ordinary device and clock profile unchanged by default.
  case ${QEMU_I8042:-on} in
    on) ;;
    off)
      [[ $machine == q35 ]] || { echo 'Disabling i8042 requires Q35' >&2; exit 2; }
      machine_arg+=,i8042=off ;;
    *) echo 'QEMU_I8042 must be on or off' >&2; exit 2 ;;
  esac
  tcg_thread=${TCG_THREAD:-multi}; [[ $tcg_thread == multi || $tcg_thread == single ]] || exit 2; accel_arg=$accel; [[ $accel == tcg ]] && accel_arg="tcg,thread=$tcg_thread"
  fw=(); vars_copy=
  if [[ -n ${OVMF_FD:-} ]]; then fw=(-bios "$OVMF_FD")
  elif [[ -n ${OVMF_CODE:-} && -n ${OVMF_VARS:-} ]]; then vars_copy=$r/OVMF_VARS.fd; cp "$OVMF_VARS" "$vars_copy"; fw=(-drive "if=pflash,format=raw,readonly=on,file=$OVMF_CODE" -drive "if=pflash,format=raw,file=$vars_copy")
  else
    for p in /usr/share/ovmf/OVMF.fd /usr/share/OVMF/OVMF.fd /usr/share/qemu/OVMF.fd; do [[ -f $p ]] && fw=(-bios "$p") && break; done
    if ((${#fw[@]}==0)); then for d in /usr/share/OVMF /usr/share/ovmf /usr/share/edk2/x64; do if [[ -f $d/OVMF_CODE.fd && -f $d/OVMF_VARS.fd ]]; then vars_copy=$r/OVMF_VARS.fd; cp "$d/OVMF_VARS.fd" "$vars_copy"; fw=(-drive "if=pflash,format=raw,readonly=on,file=$d/OVMF_CODE.fd" -drive "if=pflash,format=raw,file=$vars_copy"); break; fi; done; fi
  fi
  ((${#fw[@]})) || { echo 'OVMF not found' >&2; exit 1; }; image=${HOBBYOS_IMAGE:-hobbyos.img}; [[ -f $image ]] || { echo "HobbyOS image missing: $image" >&2; exit 1; }
  kernel=${HOBBYOS_KERNEL:-kernel.elf}; [[ -f $kernel ]] || { echo "HobbyOS kernel missing: $kernel" >&2; exit 1; }
  input_devices=()
  if [[ $machine == q35 ]]; then
    input_devices=(-device nec-usb-xhci,id=xhci,msi=on,msix=off \
      -device usb-kbd,bus=xhci.0)
  fi
  case ${QEMU_DEVICE_PROFILE:-direct} in
    direct) ;;
    hub-keyboard)
      [[ $machine == q35 && ${SMP:-1} == 4 ]] || { echo 'hub-keyboard requires Q35/SMP4' >&2; exit 2; }
      input_devices=(-device nec-usb-xhci,id=xhci,msi=on,msix=off
        -device usb-hub,id=testhub,bus=xhci.0,port=1
        -device usb-kbd,bus=xhci.0,port=1.1) ;;
    *) echo 'Unsupported device profile' >&2; exit 2 ;;
  esac
  gdb_args=(); pause_args=()
  if [[ -n ${QEMU_GDB_SOCKET:-} ]]; then
    gdb_args=(-chardev "socket,path=$gdbsock,server=on,wait=off,id=agent_gdb" \
      -gdb chardev:agent_gdb)
  fi
  case ${QEMU_START_PAUSED:-0} in
    0) ;;
    1) pause_args=(-S) ;;
    *) echo 'QEMU_START_PAUSED must be 0 or 1' >&2; exit 2 ;;
  esac
  : >"$serial"; : >"$debug"; : >"$trace"
  serial_args=(-serial "file:$serial")
  if [[ -n ${QEMU_SERIAL_SOCKET:-} ]]; then
    serial_args=(-chardev "socket,id=observed_serial,path=$QEMU_SERIAL_SOCKET" -serial chardev:observed_serial)
  fi
  if [[ -n ${QEMU_SERIAL_SECOND_SOCKET:-} ]]; then
    serial_args+=(-chardev "socket,id=lab_serial_2,path=$QEMU_SERIAL_SECOND_SOCKET" -serial chardev:lab_serial_2)
  fi
  launch=("$qemu" -machine "$machine_arg" -accel "$accel_arg" -cpu "$cpu" -smp "$smp_geometry" -m "${MEM:-2G}" "${fw[@]}" -net none -drive "file=$image,format=raw,cache=writeback" "${serial_args[@]}" -debugcon "file:$debug" -global isa-debugcon.iobase=0x402 "${fault_args[@]}" -D "$trace" "${input_devices[@]}" -display none -monitor "unix:$sock,server=on,wait=off" -qmp "unix:$qmpsock,server=on,wait=off" "${gdb_args[@]}" "${pause_args[@]}" -daemonize -pidfile "$pidf")
  launch+=("${diagnostic_ram[@]}" "${numa_args[@]}")
  if [[ -n ${IRQ_DIAGNOSTIC_EXIT_TRACE:-} ]]; then
    [[ ( $IRQ_DIAGNOSTIC_EXIT_TRACE == qemu-hpet-read-correlation-v1 || $IRQ_DIAGNOSTIC_EXIT_TRACE == qemu-hpet-counter-correlation-v2 ) && $machine == q35 && $accel == kvm && ${SMP:-1} == 8 && ${MEM:-2G} == 2G && ${QEMU_FAULT_TRACE:-0} == 0 ]] || { echo 'Invalid diagnostic exit trace profile' >&2; exit 2; }
    launch+=(-msg timestamp=on)
  fi
  if [[ -n ${QEMU_VM_ID:-} ]]; then launch+=(-uuid "$QEMU_VM_ID"); fi
  if [[ ${HOBBYOS_NUMA_INTEGRATION:-} == c16-v1 ]]; then
    [[ -n ${HOBBYOS_TEST_ARTIFACT:-} && -z ${QEMU_LAUNCH_RECEIPT:-} ]] || {
      echo 'C16 bring-up needs its own artifact directory and launch receipt' >&2; exit 2; }
    c16_admission=$(python3 -B scripts/numa_integration_current.py admit --artifact "$HOBBYOS_TEST_ARTIFACT" --runtime "$r")
    QEMU_LAUNCH_RECEIPT=$c16_admission/receipt.json
    printf '%s\n' "$c16_admission" >"$r/c16-admission-path"
  fi
  if [[ -n ${QEMU_LAUNCH_RECEIPT:-} ]]; then
    python3 scripts/qemu-launch-receipt.py "$QEMU_LAUNCH_RECEIPT" "$image" "$kernel" "${launch[@]}"
  fi
  native_disk=
  if [[ -n ${TIMER_GUEST_PROCESSES:-} ]]; then
    native_disk=$(python3 -B scripts/qemu_process.py --native-drive "$image")
  fi
  "${launch[@]}"
  if [[ -n ${TIMER_GUEST_PROCESSES:-} ]]; then
    # A failed observer can return before the parent records a successful
    # start. Stop only this launch, without capturing an incomplete audit.
    abort_timer_start() {
      local code=$1
      if ((code)) && live; then
        HOBBYOS_STACK_NATIVE_AUDIT= QEMU_RUNTIME="$r" bash scripts/qemu-agent.sh stop || true
      fi
      exit "$code"
    }
    trap 'abort_timer_start "$?"' EXIT
  fi
  if [[ -n ${TIMER_GUEST_PROCESSES:-} && -z ${HOBBYOS_STACK_NATIVE_AUDIT:-} ]]; then
    TIMER_NATIVE_DISK="$native_disk" python3 -B scripts/qemu_process.py "$TIMER_GUEST_PROCESSES" "$pidf" "$image" "$kernel" "${launch[@]}"
  fi
  qemu_version=$("$qemu" --version | head -n 1)
  image_hash=$(sha256sum "$image" | awk '{print $1}')
  kernel_hash=$(sha256sum "$kernel" | awk '{print $1}')
  printf 'MACHINE=%q\nACCEL=%q\nTCG_THREAD=%q\nSMP=%q\nMEM=%q\nIMAGE=%q\nIMAGE_SHA256=%q\nKERNEL_SHA256=%q\nQEMU_VERSION=%q\nGDB_SOCKET=%q\nSTART_PAUSED=%q\n' "$machine" "$accel" "$tcg_thread" "${SMP:-1}" "${MEM:-2G}" "$image" "$image_hash" "$kernel_hash" "$qemu_version" "${QEMU_GDB_SOCKET:-}" "${QEMU_START_PAUSED:-0}" >"$envf"
  if [[ ${HOBBYOS_VALIDATION_CONTRACT:-} == guarded-kernel-stacks && -n ${HOBBYOS_STACK_NATIVE_AUDIT:-} ]]; then
    TIMER_NATIVE_DISK="$native_disk" python3 -B scripts/stack_native_audit.py prepare --runtime "$r" --kernel "$kernel" --image "$image"
  fi
  for _ in {1..50}; do [[ -S $sock && -S $qmpsock ]] && "${hmp[@]}" command 'info status' >/dev/null 2>&1 && break; sleep .1; done
  [[ -S $qmpsock ]] || { echo 'QMP socket did not appear' >&2; exit 1; }
  live || { echo 'QEMU process identity mismatch' >&2; exit 1; }
  if [[ ${HOBBYOS_NUMA_INTEGRATION:-} == c16-v1 ]]; then
    python3 -B scripts/numa_integration_current.py launched --admission "$c16_admission" --runtime "$r"
  fi
  "${hmp[@]}" command 'info status'; show_paths
  trap - EXIT;;
 status)
  show_paths; [[ -f $envf ]] && sed -n '1,4p' "$envf"; [[ -f $pidf ]] && echo "PID: $(cat "$pidf")" || echo 'PID file: absent'
  if live; then echo 'process: alive'; [[ -S $sock ]] && echo 'socket: present'; "${hmp[@]}" command 'info status'; else echo 'process: inactive or stale'; [[ -S $sock ]] && echo 'socket: stale' || echo 'socket: absent'; exit 1; fi;;
 stop)
  if ! live; then reject_unmatched; echo 'QEMU agent is not active'; rm -f "$pidf" "$sock" "$qmpsock"; exit 0; fi
  p=$(cat "$pidf"); audit_status=0
  if [[ ${HOBBYOS_VALIDATION_CONTRACT:-} == guarded-kernel-stacks && -n ${HOBBYOS_STACK_NATIVE_AUDIT:-} ]]; then
    python3 -B scripts/stack_native_audit.py capture --runtime "$r" || audit_status=$?
  fi
  python3 -B scripts/qemu_process.py --stop "$p" "$pidf" "$sock"
  if [[ ${HOBBYOS_NUMA_INTEGRATION:-} == c16-v1 ]]; then
    python3 -B scripts/numa_integration_current.py stopped --admission "$(cat "$r/c16-admission-path")"
  fi
  rm -f "$pidf" "$sock" "$qmpsock" "$gdbsock"; echo 'QEMU agent stopped; logs preserved'; exit "$audit_status";;
 logs) for f in "$serial" "$debug" "$trace"; do echo "== $f =="; [[ -f $f ]] && tail -n "${LINES:-40}" "$f" || echo '(missing)'; done;;
 *) echo "unknown action: $act" >&2; exit 2;; esac
