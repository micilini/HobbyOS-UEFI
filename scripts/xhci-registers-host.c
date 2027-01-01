/* Real xHCI polling, handoff and ring producers. A synthetic clock advances
 * the register model only when the driver calls timer_sleep. */
#define HOBBYOS_USB_DMA_HOST 1
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../kernel/src/drivers/usb/xhci/xhci.c"

#define NS_MS UINT64_C(1000000)
#define BAR_BASE UINT64_C(0x1e4000000)
#define BAR_BYTES (256u * 4096u)
#define BIOS_OWNED (1u << 16)
#define OS_OWNED (1u << 24)
#define CNR (1u << 11)
#define PRESERVED (1u << 4)
#define UNTOUCHED UINT64_C(0xa5a5a5a5a5a5a5a5)

enum fixture {
    POLL, RESET, LEGACY, DCBAA, COMMAND, EVENT, KEYBOARD
};
static enum fixture role;
static _Alignas(8) xhci_cap_regs_t cap;
static _Alignas(8) xhci_op_regs_t op;
static _Alignas(8) uint64_t runtime_words[8];
static uint32_t bar[BAR_BYTES/4];
static uint64_t now;
static unsigned sleeps, ticks, change_at, views, refuse_view, legacy_index, limit;
static unsigned halt_after, reset_after, ready_after, halt_waits, reset_waits, ready_waits;
static bool frozen, lose_owner, retry_run, lost_halt, lost_register;
static volatile uint32_t polled;
static const mapping_handle_t handle = {.domain=1, .slot=21, .generation=91};

static void prepare(enum fixture test)
{
    role = test;
    memset(&xhci_driver[0],0,sizeof(xhci_driver[0]));
    memset(&cap,0,sizeof(cap));
    memset(&op,0,sizeof(op));
    memset(runtime_words,0xa5,sizeof(runtime_words));
    xhci_driver[0].pci_base_address = BAR_BASE;
    xhci_driver[0].cap_regs = &cap;
    xhci_driver[0].op_regs = &op;
    xhci_driver[0].run_regs = (void *)runtime_words;
    g_xhci_mapping[0].handle = handle;
    g_xhci_mapping[0].bytes = BAR_BYTES;
    now = 0;
    controller_deadline[0] = UINT64_MAX;
    frozen = lose_owner = retry_run = lost_halt = lost_register = false;
    sleeps = ticks = change_at = views = refuse_view = 0;
    limit = BAR_BYTES;
    halt_after = reset_after = ready_after = 0;
    halt_waits = reset_waits = ready_waits = 0;
    polled = 0;
}

uint64_t clock_monotonic_ns(void)
{
    ++ticks;
    return now;
}

void timer_sleep(uint64_t ms)
{
    assert(ms == (role==LEGACY ? 10u : 1u));
    assert(++sleeps < 4000);
    if (!frozen) now += ms * NS_MS;
    if (role==POLL) {
        if (sleeps==change_at) polled = 0x85;
    } else if (role==LEGACY) {
        assert(bar[legacy_index] & OS_OWNED);
        assert(bar[legacy_index+1] == 0x87654321u);
        if (sleeps==change_at) {
            bar[legacy_index] &= ~BIOS_OWNED;
            if (lose_owner) bar[legacy_index] &= ~OS_OWNED;
        }
    } else {
        assert(role==RESET);
        assert(!(op.UsbCmd & (USBCMD_RUN_STOP|USBCMD_INTE)));
        assert(op.UsbCmd & PRESERVED);
        if (op.UsbCmd & USBCMD_HC_RESET) {
            assert(op.UsbSts & USBSTS_HC_HALTED);
            if (++reset_waits==reset_after) {
                op.UsbCmd &= ~USBCMD_HC_RESET;
                op.UsbSts = (lost_halt ? 0u : USBSTS_HC_HALTED) | (ready_after ? CNR : 0);
                if (lost_register) op.UsbSts = UINT32_MAX;
            }
        } else if (!reset_waits) {
            if (++halt_waits==halt_after) {
                op.UsbSts = USBSTS_HC_HALTED;
                if (retry_run) op.UsbCmd |= USBCMD_RUN_STOP;
            }
        } else if (++ready_waits==ready_after) {
            op.UsbSts &= ~CNR;
        }
    }
}

bool owned_mapping_subview(mapping_handle_t h, size_t offset, size_t bytes, void **cpu)
{
    assert(role==LEGACY && h.generation==handle.generation && h.domain==handle.domain);
    assert(h.slot==handle.slot && bytes==4 && cpu && !(offset&3));
    assert(offset<=BAR_BYTES-4 && ++views <= 257);
    if (views==refuse_view || offset+bytes>limit) return false;
    *cpu = &bar[offset/4];
    return true;
}

static void polling(void)
{
    prepare(POLL);
    polled = 0x85;
    assert(!controller_wait(&polled, 5, 5, 0, 1) && !ticks && !sleeps);
    assert(!controller_wait(&polled, 5, 5, 1, 0) && ticks==1 && !sleeps);
    assert(controller_wait(&polled, 5, 5, 1, 1) && ticks==2 && !sleeps);
    polled = UINT32_MAX;
    assert(!controller_wait(&polled, 5, 5, 10, 1) && ticks==3 && !sleeps);
    prepare(POLL);
    change_at = 3;
    assert(controller_wait(&polled, 5, 5, 4, 4*NS_MS));
    assert(ticks==4 && sleeps==3);
    prepare(POLL);
    change_at = 3;
    assert(!controller_wait(&polled, 5, 5, 3, 4*NS_MS));
    assert(ticks==3 && sleeps==3);
    prepare(POLL);
    change_at = 3;
    assert(!controller_wait(&polled, 5, 5, 4, 3*NS_MS));
    assert(ticks==4 && sleeps==3);
    prepare(POLL);
    frozen = true;
    assert(!controller_wait(&polled, 5, 5, 1000, 1));
    assert(!now && ticks==1000 && sleeps==1000);
    puts("PASS poll cases=8 frozen_limit=1000 exclusive_deadline=1");
}

static void reset_model(unsigned halt, unsigned reset, unsigned ready)
{
    prepare(RESET);
    op.UsbCmd = USBCMD_RUN_STOP | USBCMD_INTE | PRESERVED;
    op.UsbSts = halt ? 0 : USBSTS_HC_HALTED;
    halt_after = halt;
    reset_after = reset;
    ready_after = ready;
}

static void admission(void)
{
    for (unsigned state = 1; state <= 3; ++state) {
        reset_model(0,1,0);
        controller_registers[0] = true;
        if (state & 1) op.UsbCmd |= USBCMD_HC_RESET;
        if (state & 2) op.UsbSts |= CNR;
        const uint32_t before = op.UsbCmd;
        uint64_t saved[8];
        memcpy(saved,runtime_words,sizeof(saved));
        assert(!controller_silence(0) && before == op.UsbCmd);
        assert(!memcmp(saved,runtime_words,sizeof(saved)));
        assert(!controller_halt(0, UINT64_MAX) && before == op.UsbCmd);
        assert(!xhci_reset_controller(0) && before == op.UsbCmd && sleeps == 0);
    }
    assert(boot_probe_budget(1) == UINT64_C(60000000000));
    assert(!boot_probe_budget(XHCI_CONTROLLER_LIMIT+1));
    for (unsigned n = 2; n <= XHCI_CONTROLLER_LIMIT; ++n) {
        uint64_t budget = boot_probe_budget(n);
        assert(budget && (budget + CONTROLLER_STOP_NS) * n < CONTROLLER_START_NS);
        controller_deadline[0] = budget;
        controller_deadline[1] = budget+5000;
        now = budget - 1;
        assert(xhci_enumeration_allowed(0) && xhci_enumeration_allowed(1));
        now++;
        assert(!xhci_enumeration_allowed(0) && xhci_enumeration_allowed(1));
        controller_deadline[0] = 0;
        assert(xhci_enumeration_allowed(0));
        assert(!xhci_enumeration_allowed(XHCI_CONTROLLER_LIMIT));
    }
    puts("PASS admission cases=6 reset_busy=3 budgets=3");
}

static void resets(void)
{
    reset_model(0,1,0);
    assert(xhci_reset_controller(0));
    assert(sleeps==1 && op.UsbCmd==PRESERVED && op.UsbSts==USBSTS_HC_HALTED);
    reset_model(2,3,4);
    assert(xhci_reset_controller(0));
    assert(halt_waits==2 && reset_waits==3 && ready_waits==4 && sleeps==9);
    reset_model(999,1000,999);
    assert(xhci_reset_controller(0) && sleeps==2998);
    reset_model(1000,1,0);
    frozen=true;
    assert(!xhci_reset_controller(0) && halt_waits==1000 && !reset_waits && !now);
    reset_model(0,1001,0);
    assert(!xhci_reset_controller(0) && reset_waits==1001 && !ready_waits);
    reset_model(0,1,1000);
    assert(!xhci_reset_controller(0) && ready_waits==1000);
    reset_model(0,1,0);
    op.UsbCmd=UINT32_MAX;
    assert(!xhci_reset_controller(0) && !sleeps && op.UsbCmd==UINT32_MAX);
    reset_model(0,1,0);
    op.UsbSts=UINT32_MAX;
    assert(!xhci_reset_controller(0) && !sleeps && op.UsbCmd==(USBCMD_RUN_STOP|USBCMD_INTE|PRESERVED));
    reset_model(0,1,0);
    lost_register=true;
    assert(!xhci_reset_controller(0) && sleeps==1);
    reset_model(1,1,0);
    retry_run=true;
    assert(!xhci_reset_controller(0) && halt_waits==1 && !reset_waits);
    reset_model(0,1,0);
    lost_halt=true;
    assert(!xhci_reset_controller(0) && ready_waits==1000);
    for (unsigned deadline=1; deadline<=9; ++deadline) {
        reset_model(2,3,4);
        controller_deadline[0]=deadline*NS_MS;
        assert(!xhci_reset_controller(0) && sleeps==deadline);
    }
    reset_model(2,3,4);
    controller_deadline[0]=9*NS_MS+1;
    assert(xhci_reset_controller(0) && sleeps==9);
    puts("PASS reset cases=21 halt=1000 reset=1000 ready=1000 mandatory_sleep=1 deadlines=10");
}

static void legacy_model(unsigned offset, unsigned release_after)
{
    prepare(LEGACY);
    memset(bar,0,sizeof(bar));
    cap.CapLength = 0x40;
    cap.HcsParams1 = 0x08001040;
    cap.RtsOff = 0x1000;
    cap.DbOff = 0x2000;
    cap.HccParams1 = (0x200u<<16) | 0x7fffu;
    legacy_index = 0x200u + offset;
    if (offset) bar[0x200] = (offset<<8) | 2;
    bar[legacy_index] = 1u | (release_after ? BIOS_OWNED : 0);
    bar[legacy_index+1] = 0x87654321u;
    change_at = release_after;
}

static void handoff(void)
{
    legacy_model(0,1);
    cap.HccParams1=0xffff;
    assert(xhci_bios_handoff(0, BAR_BASE) && !views && !sleeps);
    legacy_model(0,0);
    bar[0x200]=2;
    assert(xhci_bios_handoff(0, BAR_BASE) && views==1 && !sleeps);
    legacy_model(0,0);
    bar[0x200]=UINT32_MAX;
    assert(!xhci_bios_handoff(0, BAR_BASE) && views==1 && !sleeps);
    for (unsigned n=0; n<=100; ++n) {
        legacy_model(7,n);
        assert(xhci_bios_handoff(0, BAR_BASE) && sleeps==n && views==3);
        assert(now==10*NS_MS*n && bar[0x200]==0x702 && bar[0x207]==(OS_OWNED|1));
        assert(bar[0x208]==0x87650000u);
    }
    legacy_model(0,101);
    assert(!xhci_bios_handoff(0, BAR_BASE) && sleeps==100 && views==2);
    assert(bar[0x200]==(OS_OWNED|BIOS_OWNED|1) && bar[0x201]==0x87654321u);
    legacy_model(0,1);
    lose_owner=true;
    assert(!xhci_bios_handoff(0, BAR_BASE) && sleeps==1 && bar[0x201]==0x87654321u);
    for (unsigned fail=1; fail<=3; ++fail) {
        legacy_model(9,1);
        refuse_view=fail;
        assert(!xhci_bios_handoff(0, BAR_BASE) && views==fail && !sleeps);
        assert(bar[legacy_index]==(BIOS_OWNED|1) && bar[legacy_index+1]==0x87654321u);
    }
    legacy_model(0,1);
    limit=(0x200+1)*4;
    assert(!xhci_bios_handoff(0, BAR_BASE) && views==2 && !(bar[0x200]&OS_OWNED));
    legacy_model(0,1);
    assert(!xhci_bios_handoff(0, BAR_BASE-0x804) && !views);
    assert(!xhci_bios_handoff(0, BAR_BASE+BAR_BYTES-0x800) && !views);
    legacy_model(0,0);
    for (unsigned i=0; i<256; ++i) bar[0x200+i]=0x102;
    bar[0x200+255]=2;
    assert(xhci_bios_handoff(0, BAR_BASE) && views==256 && !sleeps);
    bar[0x200+255]=0x102;
    bar[0x200+256]=1;
    views=0;
    assert(!xhci_bios_handoff(0, BAR_BASE) && views==256 && bar[0x200+256]==1);
    puts("PASS handoff cases=114 delays=0-100 refused_subviews=3 cap_limit=256");
}

static void extensions(void)
{
    const unsigned bad[] = {
        4, 0x1c, 0x3c, 0x40, 0x44, 0x43c, 0x440, 0xffc, 0x1200, 0x1ffc, 0x2100
    };
    for (unsigned i = 0; i < sizeof(bad)/sizeof(bad[0]); ++i) {
        legacy_model(0,0);
        unsigned index = bad[i]/4;
        cap.HccParams1 = index << 16;
        bar[index] = 1;
        bar[index+1] = 0xdecafbad;
        assert(!xhci_bios_handoff(0, BAR_BASE));
        assert(bar[index] == 1 && bar[index+1] == 0xdecafbad && !sleeps);
    }
    /* q35 places its first extended capability at offset 0x20. */
    legacy_model(0,0);
    cap.HccParams1 = 8u << 16;
    bar[8] = 1;
    bar[9] = 0x11112222;
    assert(xhci_bios_handoff(0, BAR_BASE) && bar[9] == 0x11110000);
    puts("PASS extensions cases=12 no_alias=1");
}

/* Each DMA address is above 4 GiB and unrelated to its CPU view. Extra
 * bytes past every request catch writes beyond the published extent. */
#define DMA_COUNT 1025u
static _Alignas(4096) unsigned char arena[DMA_COUNT][8192];
static unsigned allocations, translated, barriers, fail_at, scratchpads;
static size_t lengths[DMA_COUNT];
static const unsigned char zeros[8192];

static uint64_t device_address(unsigned slot)
{
    return UINT64_C(0x300000000) + slot * UINT64_C(0x10000);
}

static void dma_model(enum fixture type, unsigned pads, unsigned failure)
{
    prepare(type);
    scratchpads=pads;
    allocations=translated=barriers=0;
    fail_at=failure;
    op.Dcbaap=op.Crcr=UNTOUCHED;
    xhci_driver[0].max_slots=63;
    /* HCSPARAMS2 bits 25:21 are the high half, 31:27 the low half.
     * The neighboring bit 26 is not part of the count. */
    cap.HcsParams2 = ((pads/32)<<21) | ((pads%32)<<27) | (1u<<26) | 0x1fffffu;
}

void console_write_debug(const char *s)
{
    assert(s && *s);
}

void console_print_dec_debug(uint64_t n)
{
    assert(role==DCBAA && n==scratchpads && n);
}

void *xhci_dma_allocate(unsigned hc, size_t bytes, size_t alignment)
{
    assert(hc == 0);
    unsigned index=allocations++;
    assert(index<DMA_COUNT && bytes && bytes<=sizeof(arena[index])-8);
    assert(index==translated);
    if (role==DCBAA) {
        unsigned total=scratchpads ? scratchpads+2 : 1;
        assert(index<total && op.Dcbaap==UNTOUCHED);
        assert(alignment==(index==1 ? 64u : 4096u));
        assert(bytes==(index==0 ? (xhci_driver[0].max_slots+1u)*8u :
                       index==1 ? scratchpads*8u : 4096u));
    } else if (role==COMMAND) {
        assert(index==0 && alignment==4096 && bytes==32*16 && op.Crcr==UNTOUCHED);
    } else {
        assert(role==EVENT && index<2);
        assert(alignment==(index ? 64u : 4096u) && bytes==(index ? 16u : 4096u));
        for (unsigned k=0; k<8; ++k) assert(runtime_words[k]==UNTOUCHED);
    }
    if (fail_at==allocations) return NULL;
    lengths[index]=bytes;
    memset(arena[index],0xa5,bytes+8);
    return arena[index];
}

uint64_t xhci_dma_address(unsigned hc, const void *cpu, size_t bytes)
{
    assert(hc == 0);
    assert(translated<allocations && translated<DMA_COUNT);
    assert(cpu==arena[translated] && bytes==lengths[translated]);
    return device_address(translated++);
}

static void guards(void)
{
    assert(translated+(fail_at!=0)==allocations);
    for (unsigned k=0; k<translated; ++k) {
        uint64_t guard;
        memcpy(&guard,arena[k]+lengths[k],8);
        assert(guard==UNTOUCHED);
    }
}

void xhci_dma_host_barrier(bool write)
{
    assert(write);
    if (role==DCBAA) {
        assert(barriers<scratchpads && translated==barriers+3);
        assert(!xhci_driver[0].dcbaa[0] && op.Dcbaap==UNTOUCHED);
        assert(((uint64_t *)arena[1])[barriers]==device_address(barriers+2));
    } else if (role==COMMAND) {
        assert(!barriers && translated==1);
        const xhci_trb_t *link=&xhci_driver[0].cmd_ring_base[31];
        assert(link->Parameter==device_address(0) && !link->Status && !link->Control);
        assert(op.Crcr==UNTOUCHED);
    } else {
        assert(role==EVENT && !barriers && translated==2);
        assert(xhci_driver[0].erst->BaseAddress==device_address(0));
        assert(xhci_driver[0].erst->Size==256 && !xhci_driver[0].erst->Reserved);
        for (unsigned k=0; k<8; ++k) assert(runtime_words[k]==UNTOUCHED);
    }
    ++barriers;
}

static void dcbaa_success(void)
{
    for (unsigned n=0; n<=1023; ++n) {
        dma_model(DCBAA,n,0);
        xhci_driver[0].max_slots=1u+n%63u;
        assert(xhci_alloc_dcbaa(0));
        assert(allocations==(n ? n+2 : 1) && barriers==n);
        assert(op.Dcbaap==device_address(0));
        assert(xhci_driver[0].dcbaa==(void *)arena[0]);
        assert(xhci_driver[0].dcbaa[0]==(n ? device_address(1) : 0));
        assert(!memcmp(arena[0]+8,zeros,lengths[0]-8));
        for (unsigned k=0; k<n; ++k) {
            assert(((uint64_t *)arena[1])[k]==device_address(k+2));
            assert(!memcmp(arena[k+2],zeros,4096));
        }
        guards();
    }
    puts("PASS dcbaa_success cases=1024 min=0 max=1023 scratchpad_buffers=523776 slots=1-63");
}

static void dcbaa_failures(void)
{
    unsigned refused=0;
    const unsigned shapes[]={0,1,31,32,37,1023};
    for (unsigned i=0; i<sizeof(shapes)/sizeof(shapes[0]); ++i) {
        unsigned pads=shapes[i], count=pads ? pads+2 : 1;
        for (unsigned failure=1; failure<=count; ++failure) {
            dma_model(DCBAA,pads,failure);
            assert(!xhci_alloc_dcbaa(0) && allocations==failure);
            assert(barriers==(failure>2 ? failure-3 : 0));
            assert(op.Dcbaap==UNTOUCHED);
            if (failure>1) assert(!memcmp(arena[0],zeros,lengths[0]));
            if (failure>2) {
                size_t written=barriers*8;
                assert(!memcmp(arena[1]+written,zeros,lengths[1]-written));
            }
            guards();
            ++refused;
        }
    }
    assert(refused==1135);
    puts("PASS dcbaa_failure cases=1135 shapes=6 register_publications=0");
}

static void commands(void)
{
    dma_model(COMMAND,0,1);
    assert(!xhci_init_command_ring(0) && allocations==1 && !barriers);
    assert(!xhci_driver[0].cmd_ring_base && op.Crcr==UNTOUCHED);
    guards();
    dma_model(COMMAND,0,0);
    assert(xhci_init_command_ring(0) && allocations==1 && barriers==1);
    assert(xhci_driver[0].cmd_ring_base==(void *)arena[0] && xhci_driver[0].cmd_ring_size==32);
    assert(xhci_driver[0].cmd_ring_enqueue_idx==0 && xhci_driver[0].cmd_ring_cycle_bit==1);
    assert(!memcmp(arena[0],zeros,31*16));
    xhci_trb_t *link=&xhci_driver[0].cmd_ring_base[31];
    assert(link->Parameter==device_address(0) && !link->Status && link->Control==((6u<<10)|3));
    assert(op.Crcr==(device_address(0)|1));
    guards();
    puts("PASS command cases=2 link=31 trbs=32 cycle=1 failed_allocations=1");
}

static void events(void)
{
    for (unsigned failure=1; failure<=2; ++failure) {
        dma_model(EVENT,0,failure);
        assert(!xhci_init_event_ring(0) && allocations==failure && !barriers);
        for (unsigned k=0; k<8; ++k) assert(runtime_words[k]==UNTOUCHED);
        assert(!xhci_driver[0].erst);
        guards();
    }
    dma_model(EVENT,0,0);
    assert(xhci_init_event_ring(0) && allocations==2 && barriers==1);
    assert(xhci_driver[0].event_ring==(void *)arena[0] && xhci_driver[0].event_ring_size==256);
    assert(!xhci_driver[0].event_ring_dequeue_idx && xhci_driver[0].event_ring_cycle_bit==1);
    assert(!memcmp(arena[0],zeros,4096));
    assert(xhci_driver[0].erst==(void *)arena[1]);
    assert(xhci_driver[0].erst->BaseAddress==device_address(0) && xhci_driver[0].erst->Size==256);
    assert(!xhci_driver[0].erst->Reserved);
    for (unsigned k=0; k<4; ++k) assert(runtime_words[k]==UNTOUCHED);
    assert(runtime_words[4]==3 && runtime_words[5]==UINT64_C(0xa5a5a5a500000001));
    assert(runtime_words[6]==device_address(1) && runtime_words[7]==(device_address(0)|8u));
    guards();
    puts("PASS event cases=3 trbs=256 erst=1 failed_allocations=2");
}

/* Exercise the transfer claim under the same exclusive conditions supplied
 * by the event and slot locks. A rejection must leave all slots intact. */
static xhci_controller_t before;
static uint8_t reports[256][8];
static xhci_trb_t keyboard_ring[256];
static unsigned refused;

static void reject_report(uint8_t slot, uint8_t dci, uint64_t param, bool data)
{
    memcpy(&before,&xhci_driver[0],sizeof(before));
    assert(!xhci_take_kbd_completion(0, slot,dci,param,data));
    assert(!memcmp(&before,&xhci_driver[0],sizeof(before)));
    ++refused;
}

static void keyboard(void)
{
    prepare(KEYBOARD);
    const uint64_t base=device_address(20);
    const unsigned s=63;
    xhci_driver[0].max_slots=s;
    for (unsigned slot=0; slot<=s; slot+=s) {
        xhci_driver[0].slot_lifecycle[slot]=123;
        xhci_driver[0].slot_retiring[slot]=XHCI_SLOT_ACTIVE;
        xhci_driver[0].slot_kbd_dci[slot]=5;
        xhci_driver[0].slot_kbd_rings[slot]=keyboard_ring;
        xhci_driver[0].slot_kbd_ring_phys[slot]=base;
        xhci_driver[0].slot_kbd_trb_buf[slot][0]=reports[0];
        xhci_driver[0].slot_kbd_pending[slot]=1;
    }
    reject_report(0,5,base,false);
    xhci_driver[0].max_slots=255;
    reject_report(64,5,base,false);
    reject_report(255,5,base,false);
    xhci_driver[0].max_slots=s-1;
    reject_report(s,5,base,false);
    xhci_driver[0].max_slots=s;
    reject_report(s,7,base,false);
    reject_report(s,5,base,true);
    reject_report(s,5,base+16,false);
    for (unsigned dci=0; dci<=1; ++dci) {
        xhci_driver[0].slot_kbd_dci[s]=dci;
        reject_report(s,dci,base,false);
    }
    xhci_driver[0].slot_kbd_dci[s]=5;
    const uint8_t retired[]={XHCI_SLOT_DISABLING,XHCI_SLOT_DISABLED,XHCI_SLOT_RETAINED};
    for (unsigned k=0; k<3; ++k) {
        xhci_driver[0].slot_retiring[s]=retired[k];
        reject_report(s,5,base,false);
    }
    xhci_driver[0].slot_retiring[s]=XHCI_SLOT_ACTIVE;
    xhci_driver[0].slot_lifecycle[s]=0;
    reject_report(s,5,base,false);
    xhci_driver[0].slot_lifecycle[s]=124;
    xhci_driver[0].slot_kbd_rings[s]=NULL;
    reject_report(s,5,base,false);
    xhci_driver[0].slot_kbd_rings[s]=keyboard_ring;
    xhci_driver[0].slot_kbd_pending[s]=0;
    reject_report(s,5,base,false);
    xhci_driver[0].slot_kbd_pending[s]=1;
    xhci_driver[0].slot_kbd_ring_phys[s]=0;
    reject_report(s,5,0,false);
    xhci_driver[0].slot_kbd_ring_phys[s]=base-1;
    reject_report(s,5,base,false);
    xhci_driver[0].slot_kbd_ring_phys[s]=base;
    reject_report(s,5,base-16,false);
    reject_report(s,5,UINT64_MAX-15,false);
    /* A stale entry at the link index must not give it buffer ownership. */
    xhci_driver[0].slot_kbd_trb_buf[s][255]=reports[255];
    reject_report(s,5,base+255*16,false);
    reject_report(s,5,base+256*16,false);
    for (unsigned off=1; off<16; ++off) reject_report(s,5,base+off,false);
    assert(refused==36);
    for (unsigned i=0; i<255; ++i) {
        unsigned other=(i+1)%255;
        xhci_driver[0].slot_kbd_trb_buf[s][i]=reports[i];
        xhci_driver[0].slot_kbd_trb_buf[s][other]=reports[other];
        xhci_driver[0].slot_kbd_pending[s]=2;
        memcpy(&before,&xhci_driver[0],sizeof(before));
        before.slot_kbd_trb_buf[s][i]=NULL;
        before.slot_kbd_pending[s]=1;
        assert(xhci_take_kbd_completion(0, s,5,base+i*16,false)==reports[i]);
        assert(!memcmp(&before,&xhci_driver[0],sizeof(before)));
        reject_report(s,5,base+i*16,false);
    }
    assert(refused==291);
    assert(xhci_take_kbd_completion(0, s,5,base,false)==reports[0]);
    assert(!xhci_driver[0].slot_kbd_pending[s] && !xhci_driver[0].slot_kbd_trb_buf[s][0]);
    puts("PASS keyboard cases=547 claimed=256 duplicates=255 invalid=36 retired=3");
}

/* Real controller routing, simulated device reply and semaphore permits. */
static spinlock_t *held;
irq_flags_t spin_lock_irqsave(spinlock_t *lock)
{
    assert(lock && !held);
    held = lock;
    return 512;
}
void spin_unlock_irqrestore(spinlock_t *lock, irq_flags_t irq)
{
    assert(held == lock && irq == 512);
    held = NULL;
}
void kpanic(const char *reason)
{
    fprintf(stderr, "unexpected panic %s\n", reason);
    __builtin_trap();
}

static unsigned signals[XHCI_CONTROLLER_LIMIT];
bool sem_signal(semaphore_t *sem)
{
    for (unsigned i = 0; i < XHCI_CONTROLLER_LIMIT; ++i) {
        if (sem == &event_wake[i]) {
            ++signals[i];
            return true;
        }
    }
    __builtin_trap();
}

static void submit(unsigned hc, uint64_t address, uint32_t type, uint8_t slot)
{
    xhci_bind_command(hc, address, type, (uint32_t)slot << 24);
    __atomic_store_n(&g_cmd_state[hc], address, __ATOMIC_RELEASE);
}

static void routing(void)
{
    const uint8_t slots[] = {1, 2, 63};
    unsigned cases = 0;
    for (unsigned i = 0; i < XHCI_CONTROLLER_LIMIT; ++i) {
        assert(driver_lifecycle_init(&controller_life[i], 77+i, 1));
        assert(driver_lifecycle_start(&controller_life[i], 2, 100) == 1);
        assert(driver_lifecycle_ready(&controller_life[i], 1, 3));
        xhci_driver[i].max_slots = 63;
    }
    for (unsigned i = 0; i < XHCI_CONTROLLER_LIMIT; ++i) {
        unsigned peer = (i + 1) % XHCI_CONTROLLER_LIMIT;
        uint64_t addr = 0x100000 + i * 4096, other = 0x100000 + peer * 4096;
        for (unsigned j = 0; j < sizeof(slots); ++j) {
            uint8_t slot = slots[j];
            uint8_t wrong = slots[(j+1) % sizeof(slots)];
            xhci_driver[i].slot_lifecycle[slot] = 9;
            xhci_driver[peer].slot_lifecycle[slot] = 9;
            submit(i, addr, TRB_TYPE_CONFIG_EP, slot);
            submit(peer, other, TRB_TYPE_CONFIG_EP, slot);
            assert(!xhci_complete_command(peer, 1, addr, 1, slot)); ++cases;
            assert(!xhci_complete_command(i, 1, other, 1, slot)); ++cases;
            assert(!xhci_complete_command(i, 1, addr, 1, wrong)); ++cases;
            assert(!xhci_complete_command(i, 1, addr, 1, 64)); ++cases;
            assert(!xhci_complete_command(i, 1, addr, 0, slot)); ++cases;
            assert(!xhci_complete_command(i, 2, addr, 1, slot)); ++cases;
            assert(!xhci_complete_command(i, 0, addr, 1, slot)); ++cases;
            assert(g_cmd_state[i] == addr && g_cmd_state[peer] == other);
            assert(xhci_complete_command(i, 1, addr, 1, slot)); ++cases;
            assert(!xhci_complete_command(i, 1, addr, 2, slot)); ++cases;
            assert(g_cmd_state[i] == (1u | 1u << 8 | (uint64_t)slot << 16));
            assert(g_cmd_state[peer] == other);
            assert(xhci_complete_command(peer, 1, other, 5, slot)); ++cases;
            assert(g_cmd_state[peer] == (1u | 5u << 8 | (uint64_t)slot << 16));
            submit(i, addr, TRB_TYPE_ADDRESS_DEVICE, slot);
            ++xhci_driver[i].slot_lifecycle[slot];
            assert(!xhci_complete_command(i, 1, addr, 1, slot)); ++cases;
            submit(i, addr, TRB_TYPE_DISABLE_SLOT, slot);
            assert(!xhci_complete_command(i, 1, addr, 1, slot)); ++cases;
            xhci_driver[i].slot_retiring[slot] = XHCI_SLOT_DISABLING;
            assert(xhci_complete_command(i, 1, addr, 1, slot)); ++cases;
            xhci_driver[i].slot_retiring[slot] = XHCI_SLOT_ACTIVE;
            submit(i, addr, TRB_TYPE_ENABLE_SLOT, 0);
            assert(!xhci_complete_command(i, 1, addr, 1, 0)); ++cases;
            assert(xhci_complete_command(i, 1, addr, 1, slot)); ++cases;
            submit(i, addr, TRB_TYPE_NOOP, 0);
            assert(!xhci_complete_command(i, 1, addr, 1, slot)); ++cases;
            assert(xhci_complete_command(i, 1, addr, 1, 0)); ++cases;
        }
    }
    const driver_stop_proof_t proof = {
        .irq_masked=true, .irq_drained=true, .workers_drained=true,
        .controller_halted=true, .bus_master_off=true, .dma_released=true
    };
    submit(0, 0x100000, TRB_TYPE_NOOP, 0);
    assert(driver_lifecycle_stop(&controller_life[0], 1, 4, 100));
    assert(driver_lifecycle_finish(&controller_life[0], 1, 5, &proof));
    assert(driver_lifecycle_start(&controller_life[0], 6, 100) == 2);
    assert(!xhci_complete_command(0, 1, 0x100000, 1, 0)); ++cases;
    assert(!xhci_complete_command(0, 2, 0x100000, 1, 0)); ++cases;
    submit(0, 0x100000, TRB_TYPE_NOOP, 0);
    assert(!xhci_complete_command(0, 1, 0x100000, 1, 0)); ++cases;
    assert(xhci_complete_command(0, 2, 0x100000, 1, 0)); ++cases;
    assert(cases == 208);
    puts("PASS routing cases=208 controllers=4 slots=1,2,63 activations=2");
}

static void mailbox(void)
{
    for (unsigned i = 0; i < XHCI_CONTROLLER_LIMIT; ++i) {
        controller_schedule(i);
        assert(!signals[i] && !event_pending[i]);
        irq_binding[i] = i+1;
    }
    for (unsigned round = 0; round < 4096; ++round)
        for (unsigned i = 0; i < XHCI_CONTROLLER_LIMIT; ++i)
            controller_schedule(i);
    for (unsigned i = 0; i < XHCI_CONTROLLER_LIMIT; ++i) {
        assert(signals[i] == 1 && event_pending[i] == i+1);
        irq_binding[i] = 0;
        controller_schedule(i);
        assert(signals[i] == 1 && event_pending[i] == i+1);
        irq_binding[i] = i+2;
        controller_schedule(i);
        assert(signals[i] == 1 && event_pending[i] == i+2);
        assert(__atomic_exchange_n(&event_pending[i], 0, __ATOMIC_ACQ_REL) == i+2);
        controller_schedule(i);
        assert(signals[i] == 2 && event_pending[i] == i+2);
    }
    puts("PASS mailbox cases=4 burst=4096 permits=2");
}

int main(int argc, char **argv)
{
    assert(argc==2);
#define RUN(name) if (!strcmp(argv[1],#name)) { name(); return 0; }
    RUN(polling)
    RUN(resets)
    RUN(admission)
    RUN(handoff)
    RUN(extensions)
    RUN(dcbaa_success)
    RUN(dcbaa_failures)
    RUN(commands)
    RUN(events)
    RUN(keyboard)
    RUN(routing)
    RUN(mailbox)
    return 2;
}
