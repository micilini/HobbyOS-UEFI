#ifndef PROTOCOL_H
#define PROTOCOL_H

#include <stdint.h>
#include <stddef.h>

#include "mem_map.h"

#define PSF1_MAGIC 0x0436
#define PSF1_MODE512 0x01

#define HOBBYOS_MAX_SERIAL_PORTS 32

#define HOBBYOS_SERIAL_KIND_NONE 0
#define HOBBYOS_SERIAL_KIND_16550_IO 1

/* Several sources may describe the same eight-register UART. A zero mask
 * denotes an older version-1 loader without provenance information. */
#define HOBBYOS_SERIAL_SOURCE_SPCR   0x01u
#define HOBBYOS_SERIAL_SOURCE_PCI    0x02u
#define HOBBYOS_SERIAL_SOURCE_LEGACY 0x04u
#define HOBBYOS_SERIAL_SOURCE_CONFIG 0x08u
#define HOBBYOS_SERIAL_SOURCE_ALL    0x0fu

/* Reject addresses in the low chipset I/O region and check all eight ports
 * in the original width before converting a firmware address to uint16_t. */
static inline int hobbyos_serial_base_valid(uint64_t base)
{
    return base >= 0x100u && base <= 0xfff8u && !(base & 7u);
}

typedef struct
{
    uint8_t magic[2];
    uint8_t mode;
    uint8_t charsize;
} Psf1_Header;

typedef struct
{
    Psf1_Header *psf_header;
    void *glyph_buffer;
} Psf1_Font;

typedef struct
{
    uint32_t Width;
    uint32_t Height;
    uint32_t Size;
    void *PixelBuffer;
} SimpleImage;

typedef struct
{
    void *BaseAddress;
    size_t BufferSize;
    uint32_t Width;
    uint32_t Height;
    uint32_t PixelsPerScanLine;
} Framebuffer;

typedef struct
{
    uint16_t io_base;
    uint8_t kind;
    uint8_t sources;
    uint32_t reserved2;
} HobbyOSSerialPort;

_Static_assert(sizeof(HobbyOSSerialPort) == 8 && offsetof(HobbyOSSerialPort, sources) == 3,
               "UART provenance uses the original reserved byte");

typedef struct
{
    uint32_t count;
    HobbyOSSerialPort ports[HOBBYOS_MAX_SERIAL_PORTS];
} HobbyOSSerialInfo;

/* Exact printable model strings only. An empty field never identifies a
 * machine. No serial numbers, UUIDs or firmware table pointers are retained. */
#define HOBBYOS_PLATFORM_NAME_BYTES 64u
typedef struct
{
    char system_vendor[HOBBYOS_PLATFORM_NAME_BYTES];
    char product[HOBBYOS_PLATFORM_NAME_BYTES];
    char board_vendor[HOBBYOS_PLATFORM_NAME_BYTES];
    char board[HOBBYOS_PLATFORM_NAME_BYTES];
    char bios_version[HOBBYOS_PLATFORM_NAME_BYTES];
} HobbyOSPlatformId;

_Static_assert(sizeof(HobbyOSPlatformId) == 320, "Platform identity ABI");

/* A PSF1 directory is never part of the handoff glyph buffer. */
static inline uint32_t hobbyos_glyph_bytes(const Psf1_Header *h)
{
    if (!h || h->magic[0] != 0x36 || h->magic[1] != 0x04 || h->mode > 5u) return 0;
    return (h->mode & PSF1_MODE512 ? 512u : 256u) * h->charsize;
}

/* Images cross the boundary tightly packed, bottom up, in BGR or BGRx. */
static inline int hobbyos_image_valid(const SimpleImage *image)
{
    if (!image || !image->PixelBuffer) return 0;
    uint64_t pixels = (uint64_t)image->Width * image->Height;
    return pixels && pixels <= UINT32_MAX / 4u &&
           (pixels * 3u == image->Size || pixels * 4u == image->Size);
}

/* The protocol version is independent of the displayed OS release.
 * The fixed prefix can be checked before any nested address is followed. */
#define HOBBYOS_BOOT_MAGIC UINT32_C(0x49424f48) /* HOBI in memory */
#define HOBBYOS_BOOT_VERSION 2u
/* The loader observed a CSM service before ExitBootServices. The kernel
 * must independently qualify any resident firmware before using it. */
#define BOOT_INFO_LEGACY_BIOS_PRESENT UINT32_C(0x2)

typedef struct
{
    uint32_t magic;
    uint16_t version;
    uint16_t header_bytes;
    uint32_t total_bytes;
    uint32_t required_flags;
} BootInfoHeader;

typedef struct
{
    BootInfoHeader header;
    Framebuffer *framebuffer;
    Psf1_Font *font;
    SimpleImage *logo;
    void *rsdp;
    MemoryMap *memory_map;
    HobbyOSSerialInfo serial;
    /* Physical EFI_RUNTIME_SERVICES address, never a callable pointer.
     * Zero when the loader cannot offer ResetSystem to the kernel. */
    uint64_t efi_runtime_table;
    HobbyOSPlatformId platform;
    /* Optional physical EFI_MEMORY_ATTRIBUTES_TABLE. Only the header
     * extent is checked in the loader. The kernel validates the contents. */
    uint64_t efi_memory_attributes;
} BootInfo;

#define HOBBYOS_BOOT_HEADER_INIT { HOBBYOS_BOOT_MAGIC, HOBBYOS_BOOT_VERSION, \
    sizeof(BootInfoHeader), sizeof(BootInfo), 0u }

_Static_assert(sizeof(BootInfoHeader) == 16 && offsetof(BootInfo, header) == 0 &&
               offsetof(BootInfo, framebuffer) == 16, "BootInfo prefix ABI");
_Static_assert(sizeof(BootInfo) == 656 && offsetof(BootInfo, serial) == 56 &&
               offsetof(BootInfo, efi_runtime_table) == 320 && offsetof(BootInfo, platform) == 328,
               "Update both sides and the BootInfo version when changing the x86-64 ABI");
_Static_assert(offsetof(BootInfo, efi_memory_attributes) == 648, "Runtime attribute table ABI");

static inline int hobbyos_boot_header_valid(const BootInfoHeader *h)
{
    return h && h->magic == HOBBYOS_BOOT_MAGIC && h->version == HOBBYOS_BOOT_VERSION &&
           h->header_bytes == sizeof(*h) && h->total_bytes == sizeof(BootInfo) &&
           !(h->required_flags & ~BOOT_INFO_LEGACY_BIOS_PRESENT);
}

#endif
