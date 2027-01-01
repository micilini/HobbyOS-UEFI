/* Actual BMP, PSF1 and EFI open functions. Only firmware services are simulated. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../bootloader/src/bmp.h"
#include "../bootloader/src/font.h"

typedef enum { BMP, PSF } Kind;
typedef enum {
    NONE, OPEN_ERROR, CLOSE_ERROR, SET_ERROR, GET_ERROR, WRONG_CURSOR,
    READ_ERROR, SHORT_READ, LONG_READ, ALLOC_ERROR, NULL_POOL
} Fault;
typedef struct {
    Kind kind;
    const unsigned char *data;
    size_t length;
    const unsigned char *expected;
    UINTN bytes;
    UINT32 width, height;
} Asset;
typedef struct {
    const Asset *asset;
    Fault fault;
    unsigned target, opened, closed, seeks, tells, reads, allocations, releases;
    UINT64 offset;
    void *pool[3];
    UINTN size[3];
} Firmware;

static Firmware mock;
static const char *label;
static unsigned accepted[2], refused[2], injected[2];
static EFI_FILE directory, file;
#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "HOST_REFUSAL %s fault=%u index=%u line=%u %s\n", \
            label, mock.fault, mock.target, __LINE__, #x); exit(97); \
} } while (0)

UINTN Print(const CHAR16 *format, ...)
{
    CHECK(format);
    return 0;
}

static EFI_STATUS EFIAPI open_file(EFI_FILE *dir, EFI_FILE **result, CHAR16 *path,
                                   UINT64 mode, UINT64 flags)
{
    CHECK(dir == &directory && path && result && mode == EFI_FILE_MODE_READ && !flags);
    CHECK(!mock.opened && !mock.closed);
    if (mock.fault == OPEN_ERROR) return EFI_NOT_FOUND;
    mock.opened = 1;
    *result = &file;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI close_file(EFI_FILE *self)
{
    CHECK(self == &file && mock.opened && !mock.closed);
    ++mock.closed;
    return mock.fault == CLOSE_ERROR ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}

static EFI_STATUS EFIAPI seek(EFI_FILE *self, UINT64 position)
{
    CHECK(self == &file && mock.opened && !mock.closed);
    if (++mock.seeks == mock.target && mock.fault == SET_ERROR) return EFI_DEVICE_ERROR;
    mock.offset = position == UINT64_MAX ? mock.asset->length : position;
    CHECK(mock.offset <= mock.asset->length);
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI tell(EFI_FILE *self, UINT64 *position)
{
    CHECK(self == &file && mock.opened && !mock.closed && position);
    if (++mock.tells == mock.target && mock.fault == GET_ERROR) return EFI_DEVICE_ERROR;
    *position = mock.offset;
    if (mock.tells == mock.target && mock.fault == WRONG_CURSOR) ++*position;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI read_file(EFI_FILE *self, UINTN *size, VOID *destination)
{
    CHECK(self == &file && mock.opened && !mock.closed && size && *size && destination);
    CHECK(mock.offset <= mock.asset->length && *size <= mock.asset->length - mock.offset);
    ++mock.reads;
    if (mock.reads == mock.target && mock.fault == SHORT_READ) --*size;
    memcpy(destination, mock.asset->data + mock.offset, *size);
    mock.offset += *size;
    if (mock.reads == mock.target && mock.fault == LONG_READ) ++*size;
    if (mock.reads == mock.target && mock.fault == READ_ERROR) return EFI_DEVICE_ERROR;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI allocate(EFI_MEMORY_TYPE type, UINTN bytes, VOID **block)
{
    CHECK(type == EfiLoaderData && block && bytes && bytes <= 1080000 && mock.allocations < 3);
    unsigned i = mock.allocations++;
    if (mock.allocations == mock.target && mock.fault == ALLOC_ERROR) {
        *block = (void *)(uintptr_t)1; /* Output does not confer ownership on failure. */
        return EFI_OUT_OF_RESOURCES;
    }
    if (mock.allocations == mock.target && mock.fault == NULL_POOL) {
        *block = NULL;
        return EFI_SUCCESS;
    }
    *block = mock.pool[i] = malloc(bytes);
    CHECK(*block);
    memset(*block, 0xa5, bytes);
    mock.size[i] = bytes;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI release(VOID *p)
{
    CHECK(p);
    for (unsigned i = 0; i < mock.allocations; ++i) {
        if (mock.pool[i] == p) {
            ++mock.releases;
            mock.pool[i] = NULL;
            free(p);
            return EFI_SUCCESS;
        }
    }
    CHECK(0);
    return EFI_INVALID_PARAMETER;
}

static EFI_FILE directory = {.Open = open_file};
static EFI_FILE file = {.Close = close_file, .Read = read_file,
                        .SetPosition = seek, .GetPosition = tell};
static EFI_BOOT_SERVICES services = {.AllocatePool = allocate, .FreePool = release};
EFI_BOOT_SERVICES *BS = &services;

static void check_owned(void *p, UINTN bytes)
{
    CHECK(p);
    for (unsigned i = 0; i < mock.allocations; ++i) {
        if (mock.pool[i] == p) {
            CHECK(mock.size[i] == bytes);
            return;
        }
    }
    CHECK(0);
}

static void run(const char *name, const Asset *asset, Fault fault, unsigned target, int valid)
{
    label = name;
    mock = (Firmware){.asset=asset, .fault=fault, .target=target};
    void *result = asset->kind == BMP ? (void *)load_bmp_image(&directory, L"test.bmp")
                                     : (void *)load_psf_font(&directory, L"test.psf");
    CHECK(mock.opened == (fault != OPEN_ERROR) && mock.opened == mock.closed);
    if (valid) {
        CHECK(result && !mock.releases && mock.offset == asset->length);
        if (asset->kind == BMP) {
            SimpleImage *image = result;
            check_owned(image, sizeof(*image));
            CHECK(image->Width == asset->width && image->Height == asset->height);
            CHECK(image->Size == asset->bytes);
            check_owned(image->PixelBuffer, asset->bytes);
            CHECK(!memcmp(image->PixelBuffer, asset->expected, asset->bytes));
            release(image->PixelBuffer);
        } else {
            Psf1_Font *font = result;
            check_owned(font, sizeof(*font));
            check_owned(font->psf_header, sizeof(Psf1_Header));
            CHECK(!memcmp(font->psf_header, asset->data, sizeof(Psf1_Header)));
            check_owned(font->glyph_buffer, asset->bytes);
            CHECK(!memcmp(font->glyph_buffer, asset->expected, asset->bytes));
            release(font->glyph_buffer);
            release(font->psf_header);
        }
        release(result);
        ++accepted[asset->kind];
    } else {
        CHECK(!result);
        if (fault == NONE) ++refused[asset->kind];
        else ++injected[asset->kind];
    }
    for (unsigned i = 0; i < 3; ++i) CHECK(!mock.pool[i]);
}

static void exercise(const char *name, const Asset *asset)
{
    run(name, asset, NONE, 0, 1);
    Firmware good = mock;
    run(name, asset, OPEN_ERROR, 0, 0);
    run(name, asset, CLOSE_ERROR, 0, 0);
    for (unsigned i = 1; i <= good.seeks; ++i) run(name, asset, SET_ERROR, i, 0);
    for (unsigned i = 1; i <= good.tells; ++i) {
        run(name, asset, GET_ERROR, i, 0);
        run(name, asset, WRONG_CURSOR, i, 0);
    }
    for (unsigned i = 1; i <= good.reads; ++i) {
        run(name, asset, READ_ERROR, i, 0);
        run(name, asset, SHORT_READ, i, 0);
        run(name, asset, LONG_READ, i, 0);
    }
    for (unsigned i = 1; i <= good.allocations; ++i) {
        run(name, asset, ALLOC_ERROR, i, 0);
        run(name, asset, NULL_POOL, i, 0);
    }
}

static void put16(unsigned char *p, UINT16 v)
{
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
}

static void put32(unsigned char *p, UINT32 v)
{
    put16(p, (UINT16)v);
    put16(p+2, (UINT16)(v >> 16));
}

static void bitmaps(void)
{
    unsigned char data[192], expected[64];
    for (unsigned depth = 3; depth <= 4; ++depth) {
        for (unsigned width = 1; width <= 4; ++width) {
            for (unsigned flip = 0; flip <= 1; ++flip) {
                unsigned row = width*depth, pitch = ((row + 3) / 4) * 4;
                const unsigned offset = 58;
                unsigned bytes = offset + pitch * 3;
                memset(data, 0, sizeof(data));
                data[0] = 'B'; data[1] = 'M';
                put32(data+2, bytes); put32(data+10, offset); put32(data+14, 40);
                put32(data+18, width); put32(data+22, flip ? -3 : 3);
                put16(data+26, 1); put16(data+28, depth*8);
                put32(data+34, flip ? pitch*3 : 0);
                memset(data+offset, 0xed, pitch*3);
                for (unsigned j = 0; j < 3; ++j) {
                    for (unsigned k = 0; k < row; ++k) {
                        unsigned char sample = (unsigned char)(50*j + k);
                        expected[j*row + k] = sample;
                        data[offset + (flip ? 2-j : j)*pitch + k] = sample;
                    }
                }
                Asset image = {BMP, data, bytes, expected, row*3, width, 3};
                if (depth == 3 && width == 1 && flip) exercise("bmp-top-down", &image);
                else run("bmp-layout", &image, NONE, 0, 1);
            }
        }
    }
    Asset bad = {.kind=BMP, .data=data, .length=106};
    unsigned char original[sizeof(data)];
    memcpy(original, data, sizeof(data));
    static const struct { const char *name; unsigned offset; UINT32 value; } errors[] = {
        {"bad-magic",0,0}, {"file-length",2,105}, {"reserved",6,1}, {"dib",14,12},
        {"before-headers",10,53}, {"offset-past-end",10,UINT32_MAX}, {"short-payload",10,59},
        {"palette",46,2}, {"zero-width",18,0}, {"negative-width",18,UINT32_MAX},
        {"zero-height",22,0}, {"min-height",22,0x80000000u}, {"oversize",18,INT32_MAX},
        {"planes",26,32u<<16}, {"depth",26,1u|(16u<<16)}, {"compression",30,3},
        {"small-size",34,47}, {"large-size",34,49}
    };
    for (unsigned i = 0; i < sizeof(errors)/sizeof(errors[0]); ++i) {
        memcpy(data, original, sizeof(data));
        put32(data+errors[i].offset, errors[i].value);
        run(errors[i].name, &bad, NONE, 0, 0);
    }
    memcpy(data, original, sizeof(data));
    bad.length = 53;
    run("truncated-header", &bad, NONE, 0, 0);
    bad.length = 105;
    put32(data+2, 105);
    run("truncated-pixels", &bad, NONE, 0, 0);
}

static void fonts(void)
{
    static unsigned char data[4+512*255+4*1024];
    for (unsigned mode = 0; mode <= 5; ++mode) {
        unsigned count = (mode & 1) ? 512 : 256;
        unsigned size = mode == 1 ? 255 : 1;
        unsigned bytes = count * size;
        data[0] = 0x36; data[1] = 0x04; data[2] = mode; data[3] = size;
        for (unsigned i = 0; i < bytes; ++i) data[4+i] = (unsigned char)(i % 251);
        unsigned last = 4 + bytes;
        if (mode >= 2) {
            for (unsigned i = 0; i < count; ++i) {
                if (mode >= 4) { put16(data+last, 0xfffe); last += 2; }
                put16(data+last, i); last += 2;
                put16(data+last, 0xffff); last += 2;
            }
        }
        Asset font = {PSF, data, last, data+4, bytes, 0, 0};
        if (mode == 3) exercise("psf-512-unicode", &font);
        else run("psf-layout", &font, NONE, 0, 1);
        --font.length;
        run("truncated-font", &font, NONE, 0, 0);
    }
    Asset bad = {.kind=PSF, .data=data, .length=4+512+6*512};
    data[0] = 0; run("psf-magic", &bad, NONE, 0, 0); data[0] = 0x36;
    data[3] = 0; run("zero-char-height", &bad, NONE, 0, 0); data[3] = 1;
    data[2] = 8; run("unknown-mode", &bad, NONE, 0, 0);
    data[2] = 3; run("sequence-without-flag", &bad, NONE, 0, 0);
    data[2] = 5;
    put16(data+4+512+2, 0xffff); run("empty-sequence", &bad, NONE, 0, 0);
    put16(data+4+512+2, 0);
    put16(data+bad.length-2, 0); run("missing-terminator", &bad, NONE, 0, 0);
    put16(data+bad.length-2, 0xffff);
    bad.length += 2; run("directory-trailer", &bad, NONE, 0, 0);
    bad.length = 4+512; run("missing-directory", &bad, NONE, 0, 0);
    bad.length = 4+511; run("short-glyphs", &bad, NONE, 0, 0);
    bad.length = 3; run("short-psf-header", &bad, NONE, 0, 0);
}

static void real_asset(Kind kind, const char *path)
{
    label = path;
    FILE *input = fopen(path, "rb");
    CHECK(input && !fseek(input, 0, SEEK_END));
    long bytes = ftell(input);
    CHECK(bytes == (kind == BMP ? 1080054 : 5312) && !fseek(input, 0, SEEK_SET));
    unsigned char *raw = malloc((size_t)bytes);
    CHECK(raw && fread(raw, 1, (size_t)bytes, input) == (size_t)bytes && !fclose(input));
    Asset actual = kind == BMP ? (Asset){BMP, raw, bytes, raw+54, 1080000, 600, 600}
                               : (Asset){PSF, raw, bytes, raw+4, 4096, 0, 0};
    exercise(kind == BMP ? "real-bmp" : "real-psf", &actual);
    free(raw);
}

int main(int argc, char **argv)
{
    CHECK(argc == 3);
    bitmaps();
    fonts();
    real_asset(BMP, argv[1]);
    real_asset(PSF, argv[2]);
    printf("{\"bmp\":{\"accepted\":%u,\"refused\":%u,\"efi_failures\":%u},"
           "\"psf\":{\"accepted\":%u,\"refused\":%u,\"efi_failures\":%u}}\n",
           accepted[BMP], refused[BMP], injected[BMP], accepted[PSF], refused[PSF], injected[PSF]);
    return 0;
}
