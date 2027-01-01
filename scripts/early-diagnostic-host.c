/* Exercise the loader's last safe firmware boundary. Only the final serial
 * fragment escapes the test. QEMU checks the actual CLI and HLT bytes. */
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include "../bootloader/src/starter.c"
#define gop_begin_handoff draw_handoff
#include "../bootloader/src/gop.c"
#undef gop_begin_handoff

EFI_SYSTEM_TABLE *SystemTable;

typedef enum { EARLY, WATCHDOG, NO_RSDP, BAD_FB, BAD_MAP, BAD_RANGE,
               EXIT_DENIED, STALE, RETRY_MAP, RETURNED } Scenario;

static _Alignas(EFI_PAGE_SIZE) struct {
    MemoryMap map;
    EfiMemoryDescriptor descriptor;
    Framebuffer fb;
    UINT8 rsdp[20];
    HandoffRecords handoff;
} arena;
_Static_assert(sizeof(arena) <= EFI_PAGE_SIZE, "host handoff arena");
static Scenario scenario;
static unsigned maps, attempts, watchdogs, graphics, entries;
static BootInfo original;
static jmp_buf finished;
static char output[1024];

void CopyMem(void *dst, const void *src, UINTN length)
{
    assert(!graphics && !attempts);
    memcpy(dst, src, length);
}

INTN CompareMem(const void *left, const void *right, UINTN length)
{
    assert(!graphics && !attempts);
    return memcmp(left, right, length);
}

UINTN Print(const CHAR16 *text, ...)
{
    assert(text && !graphics && !attempts);
    return 0;
}

void *handoff_pages(UINTN bytes)
{
    assert(!graphics && !attempts && bytes == sizeof(HandoffRecords));
    return &arena.handoff;
}

EFI_STATUS refresh_memory_map(MemoryMap *map)
{
    assert(map == &arena.map && maps == graphics + attempts);
    map->MapKey = ++maps;
    if ((graphics && scenario == BAD_MAP) || (attempts && scenario == RETRY_MAP))
        return EFI_COMPROMISED_DATA;
    return EFI_SUCCESS;
}

void gop_begin_handoff(void)
{
    assert(!graphics && !attempts && maps == 1);
    ++graphics;
    if (scenario == BAD_RANGE)
        arena.handoff.framebuffer.BaseAddress = &arena.map;
}

static EFI_STATUS EFIAPI watchdog(UINTN timeout, UINT64 code, UINTN size, CHAR16 *text)
{
    assert(!watchdogs && !graphics && !attempts && !timeout && !code && !size && !text);
    ++watchdogs;
    return scenario == WATCHDOG ? EFI_UNSUPPORTED : EFI_SUCCESS;
}

static EFI_STATUS EFIAPI leave(EFI_HANDLE image, UINTN key)
{
    assert(graphics == 1 && image == &original && key == maps && key == attempts + 2);
    ++attempts;
    /* Even a failed ExitBootServices may remove the other services. */
    BS->SetWatchdogTimer = NULL;
    if (scenario == STALE || scenario == RETRY_MAP) return EFI_INVALID_PARAMETER;
    BS = NULL;
    return scenario == EXIT_DENIED ? EFI_ACCESS_DENIED : EFI_SUCCESS;
}

EFI_BOOT_SERVICES *BS;

static void returned_entry(BootInfo *info)
{
    assert(!BS && scenario == RETURNED && info == &arena.handoff.info && !entries);
    assert(hobbyos_boot_header_valid(&info->header) && attempts == 1);
    ++entries;
}

void serial_write_all(const BootInfo *info, const char *text)
{
    assert(info == &original && text && watchdogs == 1);
    assert(strlen(output) + strlen(text) < sizeof(output));
    strcat(output, text);
    if (!strcmp(text, " action=halt rx=off\n")) longjmp(finished, 1);
}

void serial_write_hex64_all(const BootInfo *info, uint64_t value)
{
    char hex[17];
    assert(snprintf(hex, sizeof(hex), "%016lX", (unsigned long)value) == 16);
    serial_write_all(info, hex);
}

static void check(Scenario test, const char *phase, const char *reason,
                  EFI_STATUS code, const char *state, unsigned exits)
{
    static EFI_BOOT_SERVICES services;
    services = (EFI_BOOT_SERVICES){.SetWatchdogTimer=watchdog, .ExitBootServices=leave};
    BS = &services;
    scenario = test;
    maps = attempts = watchdogs = graphics = entries = 0;
    output[0] = 0;
    memset(&arena, 0, sizeof(arena));
    arena.descriptor = (EfiMemoryDescriptor){.Type=EFI_LOADER_DATA,
        .PhysicalStart=(UINTN)&arena, .NumberOfPages=1};
    arena.map = (MemoryMap){.Base=&arena.descriptor, .Size=sizeof(arena.descriptor),
                            .DescriptorSize=sizeof(arena.descriptor)};
    arena.fb = (Framebuffer){(void *)0x80000000, 640*480*4, 640, 480, 640};
    memcpy(arena.rsdp, "RSD PTR ", 8);
    original = (BootInfo){.header=HOBBYOS_BOOT_HEADER_INIT, .memory_map=&arena.map,
                          .rsdp=arena.rsdp, .framebuffer=&arena.fb};
    if (test == NO_RSDP) original.rsdp = NULL;
    if (test == BAD_FB) arena.fb.PixelsPerScanLine = 639;
    if (!setjmp(finished)) {
        if (test == EARLY || test == WATCHDOG)
            stop_before_handoff(&original, "volume", (BootFailure){"filesystem", EFI_NO_MEDIA});
        start_kernel(&original, (void *)returned_entry, &original);
    }
    char expected[512], legacy[128] = "";
    if (test >= NO_RSDP && test != RETURNED)
        snprintf(legacy, sizeof(legacy), "[UEFI] ERROR: %s status=0x%016lX\n",
                 test == NO_RSDP || test == BAD_FB ? "low handoff" : "final memory map/exit",
                 (unsigned long)code);
    snprintf(expected, sizeof(expected),
             "%s[UEFI][STOP] source=current phase=%s reason=%s status=0x%016lX "
             "services=%s watchdog=%s action=halt rx=off\n",
             legacy, phase, reason, (unsigned long)code, state, test == WATCHDOG ? "unknown" : "off");
    assert(!strcmp(output, expected));
    assert(watchdogs == 1 && entries == (test == RETURNED) && attempts == exits);
    assert(graphics == (test >= BAD_MAP));
}

/* QueryMode and the active mode have independent sizes. Put truncated
 * active records on an inaccessible page to catch even a speculative
 * field read followed by an otherwise correct refusal. */
typedef enum { SHORT_NATIVE, SHORT_SELECTED, SHORT_FAILED, COMPLETE } ModeCase;
static ModeCase mode_case;
static EFI_GRAPHICS_OUTPUT_MODE_INFORMATION modes[2], *guard;
static unsigned queries, frees, sets, draws;

static EFI_STATUS EFIAPI query_mode(EFI_GRAPHICS_OUTPUT_PROTOCOL *self, UINT32 index,
                                   UINTN *size, EFI_GRAPHICS_OUTPUT_MODE_INFORMATION **info)
{
    assert(self == gop && index == queries && index < 2 && queries == frees);
    *size = sizeof(modes[0]);
    *info = &modes[queries++];
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI free_mode(void *info)
{
    assert(frees < queries && info == &modes[frees]);
    ++frees;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI select_mode(EFI_GRAPHICS_OUTPUT_PROTOCOL *self, UINT32 index)
{
    assert(self == gop && index == 1 && !sets && queries == 2 && frees == 2);
    ++sets;
    self->Mode->Mode = index;
    self->Mode->Info = mode_case == COMPLETE ? &modes[1] : guard;
    self->Mode->SizeOfInfo = sizeof(modes[1]) - (mode_case != COMPLETE);
    return mode_case == SHORT_FAILED ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}

static EFI_STATUS EFIAPI draw(EFI_GRAPHICS_OUTPUT_PROTOCOL *self,
                              EFI_GRAPHICS_OUTPUT_BLT_PIXEL *pixels,
                              EFI_GRAPHICS_OUTPUT_BLT_OPERATION op,
                              UINTN sx, UINTN sy, UINTN dx, UINTN dy,
                              UINTN width, UINTN height, UINTN delta)
{
    assert(self == gop && pixels && mode_case == COMPLETE && !sx && !sy && !delta);
    if (op == EfiBltVideoFill) assert(width == 800 && height == 600 && !dx && !dy);
    else assert(op == EfiBltBufferToVideo && width == BOOT_SPINNER_SIZE && height == width);
    ++draws;
    return EFI_SUCCESS;
}

static void check_mode(ModeCase test)
{
    EFI_BOOT_SERVICES services = {.FreePool=free_mode};
    BS = &services;
    mode_case = test;
    queries = frees = sets = draws = 0;
    modes[0] = (EFI_GRAPHICS_OUTPUT_MODE_INFORMATION){.HorizontalResolution=640,
        .VerticalResolution=480, .PixelsPerScanLine=640};
    modes[1] = (EFI_GRAPHICS_OUTPUT_MODE_INFORMATION){.HorizontalResolution=800,
        .VerticalResolution=600, .PixelsPerScanLine=800};
    EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE mode = {.MaxMode=2,
        .Info=test == SHORT_NATIVE ? guard : &modes[0],
        .SizeOfInfo=sizeof(modes[0]) - (test == SHORT_NATIVE),
        .FrameBufferBase=0x80000000, .FrameBufferSize=800*600*4};
    EFI_GRAPHICS_OUTPUT_PROTOCOL protocol = {.Mode=&mode, .QueryMode=query_mode,
                                             .SetMode=select_mode, .Blt=draw};
    gop = &protocol;
    Framebuffer *fb = get_framebuffer(NULL);
    assert(queries == (test == SHORT_NATIVE ? 0u : 2u) && frees == queries);
    assert(sets == (test != SHORT_NATIVE));
    draw_handoff();
    if (test == COMPLETE) {
        assert(fb && fb->Width == 800 && fb->Height == 600 && draws == 3);
    } else {
        BootFailure issue = gop_failure();
        assert(!fb && !draws && issue.status == EFI_PROTOCOL_ERROR);
        assert(!strcmp(issue.reason, test == SHORT_NATIVE ? "gop-interface" : "gop-mode-invalid"));
    }
    gop = NULL;
    BS = NULL;
}

int main(void)
{
    check(EARLY, "volume", "filesystem", EFI_NO_MEDIA, "active", 0);
    check(WATCHDOG, "volume", "filesystem", EFI_NO_MEDIA, "active", 0);
    check(NO_RSDP, "handoff", "rsdp", EFI_NO_MAPPING, "active", 0);
    check(BAD_FB, "handoff", "framebuffer", EFI_INVALID_PARAMETER, "active", 0);
    check(BAD_MAP, "handoff", "memory-map", EFI_COMPROMISED_DATA, "active", 0);
    check(BAD_RANGE, "handoff", "handoff-ranges", EFI_NO_MAPPING, "active", 0);
    check(EXIT_DENIED, "handoff", "exit-services", EFI_ACCESS_DENIED, "closing", 1);
    check(STALE, "handoff", "stale-map-key", EFI_INVALID_PARAMETER, "closing", 10);
    check(RETRY_MAP, "handoff", "memory-map", EFI_COMPROMISED_DATA, "closing", 1);
    check(RETURNED, "entry", "kernel-returned", EFI_ABORTED, "exited", 1);
    guard = mmap(NULL, EFI_PAGE_SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(guard != MAP_FAILED);
    check_mode(SHORT_NATIVE);
    check_mode(SHORT_SELECTED);
    check_mode(SHORT_FAILED);
    check_mode(COMPLETE);
    assert(!munmap(guard, EFI_PAGE_SIZE));
    puts("EFI_STOP checks=14 active=6 closing=3 exited=1 gop=4 PASS");
    return 0;
}
