#include "src/boot.h"
#include "src/file.h"
#include "src/utils.h"
#include "src/kernel_loader.h"
#include "src/mem.h"
#include "src/gop.h"
#include "src/acpi.h"
#include "src/font.h"
#include "src/starter.h"
#include "src/bmp.h"

#include "src/serial.h"
#include "src/legacy_bios.h"
#include "../shared/version.h"

#include <stdint.h>
#include <stddef.h>

EFI_SYSTEM_TABLE *SystemTable;

EFI_STATUS efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SysTable)
{
    SystemTable = SysTable;
    InitializeLib(ImageHandle, SystemTable);

    BootInfo boot_info;
    ZeroMem(&boot_info, sizeof(BootInfo));
    boot_info.header = (BootInfoHeader)HOBBYOS_BOOT_HEADER_INIT;
    if (legacy_bios_present(SystemTable->BootServices))
        boot_info.header.required_flags |= BOOT_INFO_LEGACY_BIOS_PRESENT;

    /* Bound firmware table reads with a snapshot taken before PCI discovery.
     * It is refreshed again for the final ExitBootServices key. */
    boot_info.rsdp = find_acpi_rsdp();
    boot_info.memory_map = get_memory_map();
    serial_discover_ports(&boot_info);
    serial_broadcast_boot_banner(&boot_info);
    serial_report_discovery(&boot_info);

    if (!boot_info.memory_map) {
        serial_write_all(&boot_info, "[UEFI] ERROR: get_memory_map failed.\n");
        stop_before_handoff(&boot_info, "memory", (BootFailure){"initial-map", initial_map_status()});
    }

    Framebuffer *fb = get_framebuffer(&boot_info);
    if (fb == NULL)
    {
        Print(L"[-] Critical: Failed to initialize Graphics Output Protocol.\n");
        serial_write_all(&boot_info, "[UEFI] ERROR: GOP failed.\n");
        stop_before_handoff(&boot_info, "graphics", gop_failure());
    }

    serial_write_all(&boot_info, "[UEFI] GOP Mode Selected: W=0x");
    serial_write_hex64_all(&boot_info, (uint64_t)fb->Width);
    serial_write_all(&boot_info, " H=0x");
    serial_write_hex64_all(&boot_info, (uint64_t)fb->Height);
    serial_write_all(&boot_info, " PPSL=0x");
    serial_write_hex64_all(&boot_info, (uint64_t)fb->PixelsPerScanLine);
    serial_write_all(&boot_info, " FB=0x");
    serial_write_hex64_all(&boot_info, (uint64_t)fb->BaseAddress);
    serial_write_all(&boot_info, " Size=0x");
    serial_write_hex64_all(&boot_info, (uint64_t)fb->BufferSize);
    serial_write_all(&boot_info, "\n");

    Print(L"HobbyOS UEFI (Bootloader)\nVersion: " HOBBYOS_VERSION
          L"\nDevelopment By: Micilini\n\n\n\n");

    Print(L"[*] Starting Bootloader...\n");
    serial_write_all(&boot_info, "[UEFI] Starting Bootloader...\n");

    EFI_FILE *root = open_root_volume(ImageHandle);
    if (root == NULL)
    {
        Print(L"[-] Critical: Failed to open root volume.\n");
        serial_write_all(&boot_info, "[UEFI] ERROR: open_root_volume failed.\n");
        stop_before_handoff(&boot_info, "volume", file_failure());
    }

    EFI_FILE *kernel_file = load_file(root, L"kernel.elf");
    if (kernel_file == NULL)
    {
        BootFailure failure = file_failure();
        if (failure.status == EFI_NOT_FOUND) {
            Print(L"[-] Critical: Kernel file not found.\n");
            serial_write_all(&boot_info, "[UEFI] ERROR: kernel.elf not found.\n");
        } else {
            Print(L"[-] Critical: Cannot open kernel file.\n");
            serial_write_all(&boot_info, "[UEFI] ERROR: kernel.elf open failed.\n");
        }
        stop_before_handoff(&boot_info, "kernel-open", failure);
    }
    Print(L"[*] Kernel file has been loaded successfully\n");
    serial_write_all(&boot_info, "[UEFI] kernel.elf loaded.\n");

    void *entry_point = load_elf_kernel(kernel_file);
    EFI_STATUS closed = kernel_file->Close ?
        uefi_call_wrapper(kernel_file->Close, 1, kernel_file) : EFI_PROTOCOL_ERROR;
    if (entry_point == NULL)
    {
        Print(L"[-] Critical: Failed to load Kernel ELF into memory.\n");
        serial_write_all(&boot_info, "[UEFI] ERROR: load_elf_kernel failed.\n");
        stop_before_handoff(&boot_info, "kernel-load", elf_failure());
    }
    if (closed != EFI_SUCCESS)
        serial_write_all(&boot_info, "[UEFI] WARN: kernel.elf close failed.\n");
    Print(L"[*] Kernel has been successfully loaded into memory\n");

    serial_write_all(&boot_info, "[UEFI] ELF mapped, entry_point=0x");
    serial_write_hex64_all(&boot_info, (uint64_t)entry_point);
    serial_write_all(&boot_info, "\n");

    Print(L"[*] Video Memory Address Obtained: 0x%lx\n", (UINT64)fb->BaseAddress);

    if (!boot_info.rsdp)
    {
        Print(L"[-] Warning: ACPI RSDP not found.\n");
        serial_write_all(&boot_info, "[UEFI] WARN: ACPI RSDP not found.\n");
    }
    else
    {
        Print(L"[*] ACPI RSDP Address Obtained: 0x%lx\n", (UINT64)boot_info.rsdp);
        serial_write_all(&boot_info, "[UEFI] ACPI RSDP=0x");
        serial_write_hex64_all(&boot_info, (uint64_t)boot_info.rsdp);
        serial_write_all(&boot_info, "\n");
    }

    Psf1_Font *font = load_psf_font(root, L"EFI\\fonts\\zap-light16.psf");
    if (font == NULL)
    {
        Print(L"[-] Error: Font file not found or invalid.\n");
        serial_write_all(&boot_info, "[UEFI] WARN: font not found.\n");
    }
    else
    {
        Print(L"[*] Font loaded successfully (CharSize: %d)\n", font->psf_header->charsize);
        serial_write_all(&boot_info, "[UEFI] Font OK.\n");
    }

    SimpleImage *logo = load_bmp_image(root, L"EFI\\images\\logo.bmp");
    if (logo == NULL)
    {
        Print(L"[-] Warning: Logo not found.\n");
        serial_write_all(&boot_info, "[UEFI] WARN: logo not found.\n");
    }
    else
    {
        Print(L"[*] Logo loaded successfully (%dx%d)\n", logo->Width, logo->Height);
        serial_write_all(&boot_info, "[UEFI] Logo OK.\n");
    }

    if (!root->Close || uefi_call_wrapper(root->Close, 1, root) != EFI_SUCCESS)
        serial_write_all(&boot_info, "[UEFI] WARN: root close failed.\n");

    MemoryMap *mem_map = boot_info.memory_map;
    EFI_STATUS map_status = refresh_memory_map(mem_map);
    if (map_status != EFI_SUCCESS)
    {
        Print(L"[-] Critical: Failed to retrieve Memory Map.\n");
        serial_write_all(&boot_info, "[UEFI] ERROR: get_memory_map failed.\n");
        stop_before_handoff(&boot_info, "memory", (BootFailure){"refresh-map", map_status});
    }
    Print(L"[*] Memory Map retrieved successfully (Key: %d)\n", mem_map->MapKey);
    serial_write_all(&boot_info, "[UEFI] MemoryMap OK.\n");

    boot_info.framebuffer = fb;
    boot_info.font = font;
    boot_info.logo = logo;

    Print(L"[*] All checks passed. Handing over control to Kernel...\n");
    serial_write_all(&boot_info, "[UEFI] Jumping to kernel...\n");

    start_kernel(ImageHandle, entry_point, &boot_info);
}
