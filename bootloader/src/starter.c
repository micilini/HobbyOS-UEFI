#include "starter.h"
#include "mem.h"
#include "gop.h"

typedef void (*KernelStartFunc)(BootInfo *);

static void *copy_low(const void *src, UINTN bytes)
{
    if (!src || !bytes) return NULL;
    if ((UINTN)src >= 4096 && (UINTN)src <= 0xffffffffULL &&
        bytes <= 0x100000000ULL - (UINTN)src) return (void *)src;
    void *copy = handoff_pages(bytes);
    if (copy) CopyMem(copy, (void *)src, bytes);
    return copy;
}

static BootInfo *prepare_low(const BootInfo *src)
{
    BootInfo *b = handoff_pages(sizeof(*b));
    if (!b) return NULL;
    *b = *src;
    b->framebuffer = copy_low(src->framebuffer, sizeof(*src->framebuffer));
    if (!b->framebuffer || !b->rsdp) return NULL;
    const UINT8 *rsdp = src->rsdp;
    UINT32 length = 20;
    if (rsdp[15] >= 2) {
        CopyMem(&length, (void *)(rsdp+20), sizeof(length));
        if (length < 36 || length > 4096) return NULL;
    }
    b->rsdp = copy_low(rsdp, length);
    if (!b->rsdp) return NULL;
    if (src->font) {
        b->font = copy_low(src->font, sizeof(*src->font));
        if (!b->font) return NULL;
        Psf1_Header *h = copy_low(src->font->psf_header, sizeof(*h));
        if (!h) return NULL;
        b->font->psf_header = h;
        UINTN bytes = (h->mode & PSF1_MODE512 ? 512u : 256u) * h->charsize;
        b->font->glyph_buffer = copy_low(src->font->glyph_buffer, bytes);
        if (!b->font->glyph_buffer) return NULL;
    }
    if (src->logo) {
        b->logo = copy_low(src->logo, sizeof(*src->logo));
        if (!b->logo) return NULL;
        b->logo->PixelBuffer = copy_low(src->logo->PixelBuffer,src->logo->Size);
        if (!b->logo->PixelBuffer) return NULL;
    }
    return b;
}

void start_kernel(EFI_HANDLE ImageHandle, void *entry_point, BootInfo *prepared_boot_info)
{
    EFI_STATUS status;

    status = uefi_call_wrapper(BS->SetWatchdogTimer, 4, 0, 0, 0, NULL);
    if (EFI_ERROR(status))
    {
        Print(L"[!] Warning: Failed to disable UEFI Watchdog (SetWatchdogTimer). Status=%r\n", status);
    }
    else
    {
        Print(L"[*] UEFI Watchdog disabled.\n");
    }

    if (prepared_boot_info == NULL)
    {
        Print(L"[-] Critical: prepared_boot_info is NULL.\n");
        while (1)
        {
        }
    }

    BootInfo *boot_info = prepare_low(prepared_boot_info);
    if (!boot_info) {
        Print(L"[-] Insufficient reachable memory for kernel handoff.\n");
        for (;;) {}
    }

    if (boot_info->serial.count > HOBBYOS_MAX_SERIAL_PORTS)
    {
        boot_info->serial.count = 0;
    }

    MemoryMap *mem_map = boot_info->memory_map;
    if (mem_map == NULL)
    {
        Print(L"[-] Critical: boot_info->memory_map is NULL.\n");
        while (1)
        {
        }
    }

    /* Last use of GOP, before the final memory map and all exit attempts.
     * The kernel cannot touch the framebuffer until its mapping is active. */
    gop_begin_handoff();
    for (unsigned retry = 0; retry < 10; ++retry) {
        status = refresh_memory_map(mem_map);
        if (EFI_ERROR(status)) break;
        status = uefi_call_wrapper(BS->ExitBootServices, 2, ImageHandle, mem_map->MapKey);
        if (status == EFI_SUCCESS) {
            ((KernelStartFunc)entry_point)(boot_info);
            for (;;) {}
        }
        if (status != EFI_INVALID_PARAMETER) break;
    }
    /* Firmware may already be partially shut down. No console services. */
    for (;;) __asm__ volatile("cli; hlt");
}
