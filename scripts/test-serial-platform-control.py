#!/usr/bin/env python3
"""Platform H2 controls with an independent byte peer and simulated monotonic clock."""
from copy import deepcopy
from itertools import count
from pathlib import Path
import re
import struct
import sys
import unittest
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parent))
import serial_platform_control as host

IDS = count(1)
MENU = "1"*64
BUILD = "23"*8
SESSION = "ab"*8
KERNELS = {"migration":"2"*64, "laboratory":"3"*64, "production":"4"*64}
APICS = tuple(range(0,48,2))
PAIR = (4,18)
FEATURES = f"{BUILD} 40c0 1 255 128 query,stats,crc32"
USB_DEVICE = ("[HUB-HP] Connect on hub slot=13 port=[USB_DEVICE] hc=0 root=2 generation=1 "
              "parent=2 port=3 slot=4 life=1 vid=0e6a pid=02c0 speed=2 tt_slot=2 tt_port=3 "
              "driver=keyboard reports=0 protocol=2 device_class=0 control_blocked=0")
USB_DRIVER = ("3[USB_DRIVER] owner=1 reservation=38 generation=1 state=ready failure=none "
              "step=none error=0 failed_generation=0 irq=0 work=0 masked=0 drained=0 halted=0 "
              "master_off=0 released=0 quarantined=0 dma_known=1 buffers=25 bytes=102400 "
              "persistent=25 inflight=0 uncertain=0 users=0")
USB_SCREEN = (b"\n  USB0 root 2 parent 2 port 3 slot 4  0e6a:02c0  keyboard\n"
              b"USB owner 1 generation 1 ready, DMA 25 buffers (102400 bytes), isolated 0\n"
              b"Last failure none at none, generation 0\n")


def crc(data):
    return "%08x" % zlib.crc32(data)


def record(tag, fields):
    body = f"@H2 {tag} {fields}".encode()
    return b"\r\n"+body+b" "+crc(body).encode()+b"\r\n"


def text(rows):
    return "".join(s+"\r\n" for s in rows).encode()


def topology(apics=APICS):
    rows = [f"[CPU][SUMMARY] PASS vendor=GenuineIntel logical_cpus={len(apics)} long_mode=1 htt=1",
            f"[CPU_TOPOLOGY][SUMMARY] schema=1 generation=1 cpus={len(apics)}"]
    for slot, apic in enumerate(apics):
        rows.append(f"[CPU_TOPOLOGY][CPU] schema=1 generation=1 slot={slot} apic={apic} "
                    f"bsp={int(not slot)} source=2 reason=0")
    return rows


def frame(i):
    k = (i-1)//2
    values = (0,65536,196608,131072,0)
    live, peak = values[k], max(values[:k+1])
    delta = live-values[k-1] if i%2 and k else 0
    return (f"[TASKMANTEST][LIVE_FRAME] frame={i} step={k} sample_ns={i*750000000} "
            f"fixed=17368 live={live} peak={peak} delta_valid={int(i>1)} delta={delta} "
            f"source_live={live} source_peak={peak} control_fixed=17368 control_live=0 "
            f"control_peak=0 control_source_live=0 control_source_peak=0 jobs={i*2}")


def stacks(cpus=24):
    mask = (1<<cpus)-1
    rows = []
    for i in range(512):
        common = f"slot={8199+i%16} generation={1+i//16} "
        pages = f"base={0xffffe00020071000+(i%16)*65536:016x} physical={0x120000+(i%16)*16384:016x} bytes=16384 "
        tail = f"requested={mask:x} acknowledged={mask:x} status=COMPLETE"
        rows.append(f"[STACK_GUARD][ALLOC] {common}{pages}request={2*i+1} {tail}")
        rows.append(f"[STACK_GUARD][RETIRE] {common}task={100+i} lifecycle={200+i} {pages}request={2*i+2} {tail}")
    return rows


def stack_wire(rows):
    records = [f"\r\n{s} crc={crc(s.encode())}\r\n".encode() for s in rows]
    data = b"".join(records)
    end = f"[TASKMANTEST][CHURN_STACK_END] alloc=512 retire=512 bytes={len(data)} crc={crc(data)} errors=0"
    return data,end


def migration(pair=PAIR, apics=APICS):
    # Minimal transport fixture. The independent workload verifier checks the measurements.
    words = [0]*1382
    words[:3] = (1,11056,len(apics))
    words[12:18] = (16384,524288,4096,10,8,1)
    words[18:20] = (apics.index(pair[0]),pair[0])
    words[31:33] = (apics.index(pair[1]),pair[1])
    names = ("supervisor","migrant","occupant","occupant","runner","runner","neighbor","runner","runner","neighbor")
    slots = (44,46,48,50,54,332,334,610,888,890)
    rows = ["[MIGRATION] BEGIN"]
    late = []
    for i,(key,name) in enumerate(zip(slots,names)):
        tid = i+40
        words[key:key+2] = (tid,tid+2)
        rows.append(f"[TASK][CREATE] id={tid} name=probe-{name} flags=0xa")
        tail = late if i == 0 else rows
        tail.append(f"[REAPER] FREE id={tid} generation={i+1} reason=NORMAL stack_bytes=16384")
        mask = (1<<len(apics))-1
        body = (f"[STACK_GUARD][RETIRE] slot=8192 task={tid} lifecycle={tid+2} bytes=16384 "
                f"request={i+10} requested={mask:x} acknowledged={mask:x} status=COMPLETE")
        tail.append(body+" crc="+crc(body.encode()))
    payload = struct.pack("<1382Q", *words)
    rows.extend(f"[MIGRATION][RAW] offset={i} data={payload[i:i+64].hex()}" for i in range(0,len(payload),64))
    rows.append(f"[MIGRATION] COMPLETE bytes={len(payload)} crc={zlib.crc32(payload):x}")
    return rows, late


class Peer:
    def __init__(self, role="laboratory", *, keyboard=False, restart=False, fragment=67, virtual=False):
        self.time = 1
        self.fragment = fragment
        self.nonce = "%016x" % next(IDS)
        self.virtual = virtual
        self.apics = tuple(range(24 if virtual==24 else 4)) if virtual else APICS
        self.pair = (1, 2) if virtual else PAIR
        self.options = dict(apics=self.apics, pair=self.pair if role == "migration" else None,
                            keyboard=keyboard, allow_restart=restart)
        self.bindings = {"id":MENU, "stage":{f"HobbyOS/roles/{k}/kernel.elf":v for k,v in KERNELS.items()}}
        self.selection = dict(menu=MENU, kernel=KERNELS[role], role=role, nonce=self.nonce)
        self.candidate = host.Candidate.selected(self.bindings, self.selection, BUILD, 0x40c0)
        controller = host.VirtualPilot if virtual else host.Live
        self.live = controller(self.candidate, self.nonce, clock=lambda:self.time, **self.options)
        self.profile = record("P", f"{SESSION} {BUILD} {role}")
        self.banner = (text(["HOBBYOS_GRUB_READY_"+MENU[:16], f"HOBBYOS_GRUB_SESSION {self.nonce} {MENU[:16]}",
                             f"HOBBYOS_GRUB_BOOT {self.nonce} {role} {KERNELS[role][:16]}",
                             "[UEFI] Starting Bootloader...", "[UEFI] kernel.elf loaded.",
                             "[CPU_TOPOLOGY][READY] schema=1 generation=1 source=2",
                             "[BOOT][SHELL_READY] PASS", "[BOOT][TEST_READY] PASS autorun=0 selftests=0",
                             "[SERIAL] ready io=40c0 115200 8N1"]) +
                       record("B", f"{SESSION} {FEATURES}")+self.profile+b"hobby> ")
        self.seq = self.received = self.usb = 0
        self.commands = []
        self.wire = bytearray()

    def feed(self, data):
        for i in range(0,len(data),self.fragment):
            self.time += 100_000
            self.live.feed(data[i:i+self.fragment])

    def send(self, expected):
        wire = bytearray()
        while self.live.sent < len(self.live.tx):
            self.time += 2_000_000
            self.live.transmit(lambda b: (wire.extend(b),1)[1])
        assert wire.endswith(b"\r") and b"\n" not in wire
        self.received += len(wire)
        self.wire.extend(wire)
        prefix,check = wire[:-1].decode().rsplit(" ",1)
        assert crc(prefix.encode())==check
        tag,key,sid,seq,length,payload=prefix.split(" ")
        assert tag=="@2" and re.fullmatch("[0-9a-f]{32}",key)
        assert sid == ("0"*16 if expected=="?" else SESSION)
        assert length==str(len(expected)) and payload == expected.encode().hex()
        if expected in ("?","#","!"):
            assert seq=="0"
        else:
            self.seq += 1
            self.commands.append(expected)
            assert int(seq)==self.seq
        return f"{SESSION} {key} {check} {seq}"

    def start(self):
        self.feed(self.banner)
        query = self.send("?")
        self.feed(record("H",query+" "+FEATURES)+self.profile)

    def accept(self, command):
        request = self.send(command)
        self.feed(record("A",request))
        if command==host.LIVE:
            self.feed(text(["[TASKMANTEST][LIVE_BEGIN] load=1 refresh_ms=750 owner=40 generation=41 "
                            "control=42 control_generation=43"]))
        return request

    def end(self, request, rc=0, output=b""):
        count = 0
        for i in range(0, len(output), 128):
            block = output[i:i+128]
            self.feed(record("D",request+f" {count} {len(block)} {block.hex()}"))
            count += 1
        self.feed(record("E",request+f" {rc} {count} {len(output)} {crc(output)} 0 {self.seq}"))

    def query(self, cmd, rows):
        request=self.accept(cmd)
        self.feed(text(rows))
        output = USB_SCREEN if cmd=="usbdiag" else text(rows)
        self.end(request,output=output)

    def cpu(self):
        self.start()
        self.query("cpu",topology(self.apics))

    def lab_until(self, target, *, stalled=False, late=None):
        if not self.commands:
            self.cpu()
        while self.live.command != target:
            cmd=self.live.command
            if self.live.waiting_for:
                self.live.confirm(self.live.waiting_for)
                continue
            if cmd=="pci":
                self.query(cmd,["[PCI][END] source=command status=COMPLETE records=1 windows=1 functions=4 omitted=0 errors=0 xhci_deferred=0"])
            elif cmd=="diag":
                self.query(cmd,["[DIAG][END] status=complete"])
            elif cmd=="usbdiag":
                self.usb+=1
                device = USB_DEVICE.replace("reports=0", f"reports={2 if self.usb>=2 else 0}")
                self.query(cmd,[device, "[HUB-HP] background", USB_DRIVER])
            elif cmd=="taskdiag input":
                event=int(self.usb>=2)
                self.query(cmd,["[TASKDIAG][INPUT] PASS route=default",
                     f"[TASKDIAG][KEYBOARD] usb_attach=1 usb_detach=0 usb_reports={event*2} usb_invalid=0 "
                     f"usb_stale=0 usb_events={event} usb_repeats=0 usb_drops=0 ps2_events=0",
                     "[TASKDIAG][INPUT-LOSS] fifo_full=0"])
            elif cmd==host.LIVE:
                request=self.accept(cmd)
                self.frames()
                escape=self.send("!")
                assert escape.split()[1]==request.split()[1]
                self.feed(record("K",escape+f" ESC {self.seq}"))
                self.feed(text(["[TASKMANTEST][LIVE] PASS load=1 frames=10 owner_cpu=0 control_cpu=1 jobs=31 retired=4 free_inflight=0"]))
                self.end(request)
            elif cmd=="mem":
                rows=["[MEM][SUMMARY] PASS pmm_total=1024 pmm_integrity=1 heap_integrity=1"]
                if self.live.index==self.live.churn_mem_index:
                    before,after = (48,48) if stalled else (16,512)
                    if late=="counter":
                        before=after=512
                    if late!="missing":
                        rows.append(f"[TASKMANTEST][CHURN_OVERLAP] before={before} after={after} rounds=512")
                self.query(cmd,rows)
            elif cmd==host.LAB[8]:
                self.query(cmd,["[TASKMANTEST][CHURN_LIVE] START rounds=512"])
                self.feed(text(["[TASKMANTEST][CHURN_STACK_BEGIN] rounds=512"]))
                data, marker = stack_wire(stacks(len(self.apics)))
                # Vary fragmentation and insert an unrelated diagnostic between records.
                save = self.fragment
                self.fragment = max(1023, self.fragment)
                self.feed(data.replace(b"\r\n\r\n", b"\r\n[USB] background\r\n\r\n", 1))
                self.fragment = save
                self.feed(text([marker]))
                if late=="complete":
                    self.feed(text(["[TASKMANTEST][CHURN_LIVE] COMPLETE rounds=512 generation_changes=32 violations=0"]))
            elif cmd==host.LAB[10]:
                rows=["[TASKMANTEST][CHURN_LIVE] PASS rounds=512 completed=512 generation_changes=32 violations=0"]
                if late!="complete":
                    rows.insert(0,"[TASKMANTEST][CHURN_LIVE] COMPLETE rounds=512 generation_changes=32 violations=0")
                self.query(cmd,rows)
            elif cmd==host.LAB[11]:
                self.query(cmd,["[TASKMANTEST][CHURN_LIVE] STOPPED"])
            else:
                raise AssertionError(cmd)

    def frames(self):
        self.feed(text([frame(i) for i in range(1,11)]+["[TASKMANTEST][LIVE_READY] frames=10 key=ESC"]))

    def stats(self, refused=0):
        request=self.send("#")
        self.feed(record("S",request+f" {self.received} 0 0 {refused} {self.seq} 0"))

    def migrate(self):
        self.cpu()
        request=self.accept("taskmantest migration 1 2" if self.virtual else "taskmantest migration 2 9")
        self.feed(record("Q",request+" H2_MIGRATION_CONTROL_V1 36 38 1"))
        return request

    def replay(self, receipt=None):
        reader = host.replay_virtual if self.virtual else host.replay
        return reader(self.candidate,self.nonce,bytes(self.live.raw),receipt or self.live.receipt(),**self.options)


class Controls(unittest.TestCase):
    def refused(self, peer, action, reason=None):
        with self.assertRaisesRegex(ValueError,reason or ".*"):
            action()
        self.assertEqual(peer.live.stage,"FAILED")
        self.assertEqual(peer.live.tx,b"")
        with self.assertRaisesRegex(ValueError,"FAILED_BOOT"):
            peer.live.transmit(lambda b:self.fail("write after failure"))

    def test_laboratory(self):
        for keyboard,stalled,fragment in ((False,False,1),(True,False,4096),(True,True,43)):
            with self.subTest(keyboard=keyboard,stalled=stalled,fragment=fragment):
                p=Peer(keyboard=keyboard,fragment=fragment)
                p.lab_until("@2#",stalled=stalled)
                p.stats()
                result=p.replay()
                self.assertEqual(result["churn"]["progressed"],not stalled)
                self.assertTrue(result["mem_accepted_before_churn_complete"])
                self.assertEqual(result["escape"],10)
                self.assertEqual(result["stacks"]["retire"],512)
                self.assertEqual(p.commands,list(p.live.commands))
                self.assertEqual(p.commands.count("mem"),2)
                self.assertEqual(p.commands.count("usbdiag"),3)
                self.assertNotIn("restart",p.commands)
                self.assertNotIn("shutdown",p.commands)
                self.assertEqual(result["stats"]["completed"],15 if keyboard else 13)
                windows=host.command_windows(p.live.raw,p.live.receipt())
                self.assertEqual([row["command"] for row in windows],p.commands)
                for row in windows:
                    if row["command"]=="usbdiag":
                        payload=p.live.raw[row["start"]:row["end"]]
                        self.assertEqual(payload.count(b"[USB_DEVICE]"),1)
                        self.assertEqual(payload.count(b"[USB_DRIVER]"),1)
                if keyboard:
                    self.assertEqual(result["keyboard"]["events"],1)
                    self.assertEqual(result["keyboard"]["reports"],2)
                self.refused(p,lambda:p.live.restart(verified_sha256=host.digest(p.live.raw),
                                                     approved_nonce=p.nonce),"RESTART_NOT_AUTHORIZED")

    def test_migration_and_virtual_boundaries(self):
        for virtual in (True,False,24):
            p=Peer("migration",virtual=virtual)
            req=p.migrate()
            rows,late=migration(p.pair,p.apics)
            p.feed(text(rows))
            p.end(req)
            self.assertEqual(p.live.stage,"RETIRING")
            p.feed(text(late))
            p.stats()
            self.assertEqual(p.replay()["apics"],list(p.apics))
            self.assertEqual(len(p.commands),2)
            self.assertEqual(p.live.reader,[36,38,1])
            other = host.replay if virtual else host.replay_virtual
            with self.assertRaisesRegex(ValueError,"REPLAY_ENVIRONMENT"):
                other(p.candidate,p.nonce,bytes(p.live.raw),p.live.receipt(),**p.options)
            self.refused(p,lambda:p.feed(record("A",req)))
        p=Peer("migration",virtual=True)
        with self.assertRaisesRegex(ValueError,"MIGRATION_PLAN"):
            host.Live(p.candidate,p.nonce,**p.options)
        with self.assertRaisesRegex(ValueError,"REUSED_BOOT"):
            host.VirtualPilot(p.candidate,p.nonce,**p.options)
        p=Peer(virtual=True,keyboard=True)
        p.lab_until("@2#")
        p.stats()
        self.assertEqual(p.replay()["stats"]["completed"],15)

    def test_virtual_smp24_is_explicit_and_ordered(self):
        p=Peer(virtual=24,keyboard=True)
        p.lab_until("@2#",stalled=True)
        p.stats()
        receipt=p.live.receipt()
        self.assertEqual(receipt["environment"],"qemu-24")
        self.assertFalse(p.replay()["churn"]["progressed"])
        with self.assertRaisesRegex(ValueError,"REPLAY_ENVIRONMENT"):
            host.replay_virtual(p.candidate,p.nonce,bytes(p.live.raw),receipt,keyboard=True)
        with self.assertRaisesRegex(ValueError,"REPLAY_ENVIRONMENT"):
            host.replay(p.candidate,p.nonce,bytes(p.live.raw),receipt,**p.options)
        for apics in (range(8), range(23), APICS, tuple(reversed(range(24)))):
            with self.assertRaisesRegex(ValueError,"VIRTUAL_PLAN"):
                host.VirtualPilot(p.candidate,p.nonce,apics=apics)
        for apics in (range(4),range(23),APICS,tuple(range(22))+(23,22)):
            p=Peer("migration",virtual=24)
            p.start()
            self.refused(p,lambda:p.query("cpu",topology(apics)),"CPU_MAP")
            self.assertEqual(p.commands,["cpu"])

    def test_mem_must_start_before_last_batch(self):
        for case in ("counter","complete","missing"):
            p=Peer()
            reason="CHURN_OBSERVATION" if case=="missing" else "CHURN_ALREADY_FINISHED"
            self.refused(p,lambda:p.lab_until("@2#",late=case),reason)

    def test_profile_and_plan(self):
        with self.assertRaisesRegex(ValueError,"PROFILE"):
            Peer("production")
        p=Peer("migration")
        for field,value in (("role","production"),("kernel",KERNELS["production"]),
                            ("menu","9"*64),("nonce","0"*16)):
            with self.assertRaises(ValueError):
                host.Candidate.selected(p.bindings,dict(p.selection,**{field:value}),BUILD,0x40c0)
        with self.assertRaisesRegex(ValueError,"AUTHORIZATION"):
            host.Live(p.candidate,"e"*16,**p.options)
        with self.assertRaisesRegex(ValueError,"REUSED_BOOT"):
            host.Live(p.candidate,p.nonce,**p.options)
        for opts in (dict(pair=(0,4)),dict(pair=(4,4)),dict(pair=(4,19)),
                     dict(apics=APICS[:-1]),dict(apics=APICS[:-1]+(0,)),dict(keyboard=True)):
            with self.assertRaises(ValueError):
                host.Live(p.candidate,p.nonce,**(p.options|opts))

    def test_boot_binding(self):
        for old,new in ((b"HOBBYOS_GRUB_READY_",b"other"),
                        (b"[UEFI] kernel.elf loaded.",b"[UEFI] no kernel"),
                        (b"autorun=0",b"autorun=1"),
                        (b"40c0",b"03f8"),
                        (b"[CPU_TOPOLOGY][READY]",b"[CPU_TOPOLOGY][CPU]"),
                        (b"laboratory",b"production")):
            p=Peer()
            self.refused(p,lambda:p.feed(p.banner.replace(old,new,1)))
            self.assertFalse(p.wire)
        p=Peer()
        denied=record("P",f"{SESSION} {BUILD} migration")
        self.refused(p,lambda:p.feed(p.banner.replace(p.profile,denied)),"PROFILE_MISMATCH")
        self.assertFalse(p.wire)

    def test_timeout_pacing_and_no_retry(self):
        p=Peer()
        p.time+=240*host.NS
        self.refused(p,p.live.check,"TIMEOUT_BOOT")
        p=Peer()
        p.feed(p.banner)
        write=lambda b:(p.wire.extend(b),1)[1]
        p.live.transmit(write)
        self.assertFalse(p.wire)
        p.time+=10_000_000
        p.live.transmit(write)
        p.live.transmit(write)
        self.assertEqual(p.wire,b"@")
        p.time+=host.PACE
        self.refused(p,lambda:p.live.transmit(lambda b:0),"SHORT_WRITE")
        p=Peer()
        p.start()
        p.accept("cpu")
        p.feed(text(topology()))
        p.time+=91*host.NS
        self.refused(p,p.live.check,"TIMEOUT_RUNNING")
        p=Peer()
        p.feed(p.banner)
        p.time-=1
        self.refused(p,p.live.check,"CLOCK")

    def test_refusal_and_transport_integrity(self):
        for damage in ("crc","early","duplicate","wrong-id","nak","lost","gap","rc","bad-end","stale"):
            with self.subTest(damage=damage):
                p=Peer()
                p.start()
                if damage=="early":
                    self.refused(p,lambda:p.feed(record("A","early")))
                    continue
                req=p.send("cpu")
                if damage=="nak":
                    self.refused(p,lambda:p.feed(record("N",req+" BUSY")))
                    continue
                if damage=="wrong-id":
                    self.refused(p,lambda:p.feed(record("A",req.replace(req.split()[1],"1"*32))),"WRONG_REQUEST")
                    continue
                if damage=="stale":
                    self.refused(p,lambda:p.feed(record("A",req.replace(SESSION,"f"*16))),"STALE_BOOT")
                    continue
                if damage=="crc":
                    self.refused(p,lambda:p.feed(record("A",req).replace(b"@H2 A",b"@H2 E")),"RECORD_CRC")
                    continue
                p.feed(record("A",req))
                p.feed(text(topology()))
                if damage=="duplicate":
                    self.refused(p,lambda:p.feed(record("A",req)))
                elif damage=="gap":
                    self.refused(p,lambda:p.feed(record("D",req+" 1 1 61")),"DATA_GAP")
                elif damage=="lost":
                    self.refused(p,lambda:p.feed(record("E",req+" 0 0 0 00000000 1 1")),"OUTPUT_LOSS")
                elif damage=="bad-end":
                    self.refused(p,lambda:p.feed(record("E",req+" 0 1 128 00000000 0 1")),"OUTPUT_CRC")
                else:
                    self.refused(p,lambda:p.end(req,rc=1),"HANDLER_RESULT")

    def test_no_migration_before_exact_cpu_inventory(self):
        for mutation in ("missing","duplicate","relabel","bad-source","overlap","extra"):
            p=Peer("migration")
            p.start()
            rows=topology()
            if mutation=="missing":
                del rows[-1]
            elif mutation=="duplicate":
                rows[-1]=rows[-2]
            elif mutation=="relabel":
                rows[-1]=rows[-1].replace("apic=46","apic=99")
            elif mutation=="bad-source":
                rows[8]=rows[8].replace("reason=0","reason=1")
            elif mutation=="overlap":
                rows[4]=rows[4].replace("apic=4","apic=6")
            else:
                rows.append(rows[2])
            self.refused(p,lambda:p.query("cpu",rows))
            self.assertEqual(p.commands,["cpu"])
            self.assertEqual(len(p.live.requests),2)

    def test_migration_failure(self):
        p=Peer("migration")
        p.cpu()
        p.accept("taskmantest migration 2 9")
        self.refused(p,lambda:p.feed(text(["[MIGRATION] BEGIN"])),"UNAUTHORIZED_MIGRATION")
        for mutation in ("pair","missing","crc","life","duplicate","no-retire"):
            p=Peer("migration")
            req=p.migrate()
            rows,late=migration((4,20) if mutation=="pair" else PAIR)
            if mutation=="missing":
                del rows[-3]
            elif mutation=="crc":
                rows[-1]+="0"
            elif mutation=="life":
                rows.extend(s.replace("lifecycle=42","lifecycle=72") for s in late)
            elif mutation=="duplicate":
                rows.extend(late*2)
            p.feed(text(rows))
            if mutation=="no-retire":
                p.end(req)
                p.time+=31*host.NS
                self.refused(p,p.live.check,"TIMEOUT_RETIRING")
            else:
                self.refused(p,lambda:p.end(req))

    def test_operator_pause_and_usb_integrity(self):
        p=Peer()
        p.lab_until("usbdiag")
        p.query("usbdiag",[USB_DEVICE,USB_DRIVER])
        self.assertEqual(p.live.waiting_for,"unplugged")
        p.time+=899*host.NS
        p.live.transmit(lambda b:self.fail("unexpected TX"))
        self.refused(p,lambda:p.live.confirm("reconnected"),"OPERATOR_ORDER")
        p=Peer()
        p.lab_until("usbdiag")
        p.query("usbdiag",[USB_DEVICE,USB_DRIVER])
        p.time+=900*host.NS
        self.refused(p,p.live.check,"TIMEOUT_OPERATOR")
        for rows in ([USB_DEVICE[:-2],USB_DRIVER],
                     [USB_DEVICE,USB_DRIVER.replace("uncertain=0","uncertain=1")],
                     [USB_DEVICE.replace("blocked=0","blocked=1"),USB_DRIVER],
                     [USB_DEVICE.replace("pid=02c0","pid=02c1"),USB_DRIVER],
                     [USB_DEVICE,USB_DEVICE,USB_DRIVER],[USB_DEVICE],[USB_DRIVER]):
            with self.assertRaises(ValueError):
                host.usb_snapshot(rows,USB_SCREEN)

    def test_keyboard_loss_and_wrong_source(self):
        baseline = dict(usb_reports=10,usb_events=5,usb_drops=0,usb_invalid=0,usb_stale=0,
                        usb_repeats=0,usb_attach=1,usb_detach=0,ps2_events=0)
        after = dict(baseline,usb_reports=12,usb_events=6)
        for field in baseline:
            corrupt = dict(after)
            corrupt[field]+=1
            with self.assertRaises(ValueError):
                host.keyboard_progress(baseline,corrupt,{"k":10},{"k":12})
        with self.assertRaises(ValueError):
            host.keyboard_progress(baseline,after,{"k":10},{"other":12})

    def test_churn_stack_provenance(self):
        rows=stacks()
        first=rows[1]
        data,end=stack_wire(rows)
        for damaged,marker in ((data,end+"0"),(data.replace(b"\r\n",b"\n",1),end),
                               (data.replace(b"task=100",b"task=901",1),end),
                               stack_wire(rows[:-1]),stack_wire(rows+rows[:1])):
            with self.assertRaises(ValueError):
                host.churn_stacks(damaged,marker,24)
        for old,new in (("physical=0000000000120000","physical=0000000000124000"),
                        ("base=ffffe00020071000","base=ffffe00020072000"),
                        ("generation=1","generation=3"),("task=100","task=101"),
                        ("lifecycle=200","lifecycle=201"),("task=100","task=0"),
                        ("request=2","request=1"),("slot=8199","slot=8200"),
                        ("acknowledged=ffffff","acknowledged=fffffe")):
            # Regenerate BOTH checksums. A semantic check must still refuse it.
            changed=rows.copy()
            changed[1]=first.replace(old,new)
            self.assertNotEqual(first,changed[1])
            with self.assertRaises(ValueError):
                host.churn_stacks(*stack_wire(changed),24)

    def test_escape_only_at_ten_and_bound_to_live(self):
        for damage in ("early","order","value","repeat","wrong-ack","without-ack","timeout"):
            p=Peer()
            p.lab_until(host.LIVE)
            req=p.accept(host.LIVE)
            if damage in ("early","order","value"):
                bad={"early":"[TASKMANTEST][LIVE_READY] frames=10 key=ESC",
                     "order":frame(2),"value":frame(1).replace("source_live=0","source_live=1")}
                self.refused(p,lambda:p.feed(text([bad[damage]])))
                self.assertNotIn("!",[r["command"] for r in p.live.requests])
                continue
            p.frames()
            esc=p.send("!")
            ack=record("K",esc+f" ESC {p.seq}")
            if damage=="repeat":
                p.feed(ack)
                self.refused(p,lambda:p.feed(ack),"ESC_ACK")
            elif damage=="wrong-ack":
                self.refused(p,lambda:p.feed(record("K",esc+" ESC 99")),"ESC_ACK")
            elif damage=="without-ack":
                self.refused(p,lambda:p.end(req))
            else:
                p.time+=10*host.NS
                self.refused(p,p.live.check,"TIMEOUT_ESC")

    def test_stats_and_restart(self):
        p=Peer(restart=True)
        p.lab_until("@2#")
        self.refused(p,lambda:p.stats(refused=1),"FINAL_STATS")
        for change in ("raw","approval","none"):
            p=Peer(restart=True)
            p.lab_until("@2#")
            p.stats()
            p.replay()
            def restart():
                p.live.restart(verified_sha256="0"*64 if change=="raw" else host.digest(p.live.raw),
                               approved_nonce="f"*16 if change=="approval" else p.nonce)
            if change!="none":
                self.refused(p,restart,"RESTART_NOT_AUTHORIZED")
                continue
            restart()
            req=p.accept("restart")
            p.feed(record("R",req+" RESTART"))
            self.assertEqual(p.live.stage,"RESTART_ACK")
            p.replay()
            self.refused(p,restart)

    def test_replay_changes(self):
        p=Peer(keyboard=True)
        p.lab_until("@2#")
        p.stats()
        record0=p.live.receipt()
        for kind in ("tx","operator","clock","hash","request"):
            damaged=deepcopy(record0)
            if kind=="tx":
                next(row for row in damaged["trace"] if row[0]=="tx")[2]^=1
            elif kind=="operator":
                next(row for row in damaged["trace"] if row[0]=="operator")[2]="unplugged"
            elif kind=="clock":
                damaged["trace"][1][1]=0
            elif kind=="request":
                damaged["requests"][1]["command"]="shutdown"
            else:
                damaged["sha256"]="0"*64
            with self.assertRaises(ValueError):
                p.replay(damaged)
        with self.assertRaises(ValueError):
            host.replay(p.candidate,p.nonce,bytes(p.live.raw)[:-1],record0,**p.options)


if __name__=="__main__":
    if not __debug__:
        raise SystemExit("run controls without optimization")
    unittest.main()
