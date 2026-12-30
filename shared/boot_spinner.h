#ifndef HOBBYOS_BOOT_SPINNER_H
#define HOBBYOS_BOOT_SPINNER_H
#include <stdint.h>

/* A grey ramp is independent of the RGB/BGR order of the GOP mode.
 * Render the complete small tile in RAM. Never read back video memory. */
#define BOOT_SPINNER_SIZE 56u
#define BOOT_SPINNER_STEPS 48u

static inline int boot_spinner_position(uint32_t width, uint32_t height,
                                        uint32_t *left, uint32_t *top)
{
    if (width < BOOT_SPINNER_SIZE || height < 3u * BOOT_SPINNER_SIZE)
        return 0;
    *left = (width - BOOT_SPINNER_SIZE) / 2;
    *top = height - height / 6 - BOOT_SPINNER_SIZE / 2;
    return 1;
}

/* Quarter sine, radius 18 px, in eighths of a pixel. */
static inline int boot_spinner_offset(unsigned phase)
{
    static const uint8_t quadrant[] = {0,19,37,55,72,88,102,114,125,133,139,143,144};
    phase %= BOOT_SPINNER_STEPS;
    unsigned index = phase % 24;
    int value = quadrant[index > 12 ? 24 - index : index];
    return phase >= 24 ? -value : value;
}

static inline void boot_spinner_frame(uint32_t *tile, unsigned phase)
{
    static const uint8_t white[] = {255,229,202,170,132,98,68,44,26,14};
    const int center = (BOOT_SPINNER_SIZE - 1) * 4;
    for (unsigned i = 0; i < BOOT_SPINNER_SIZE * BOOT_SPINNER_SIZE; ++i)
        tile[i] = 0;
    for (unsigned i = 0; i < sizeof(white); ++i) {
        unsigned angle = phase % BOOT_SPINNER_STEPS + BOOT_SPINNER_STEPS - i * 4;
        int x = center + boot_spinner_offset(angle);
        int y = center - boot_spinner_offset(angle + 12);
        int radius = 26 - (int)i;
        int outer = (radius + 4) * (radius + 4);
        int span = 16 * radius;
        for (int py = y / 8 - 4; py <= y / 8 + 4; ++py) {
            for (int px = x / 8 - 4; px <= x / 8 + 4; ++px) {
                int dx = px * 8 - x, dy = py * 8 - y;
                int cover = outer - dx * dx - dy * dy;
                if (cover <= 0) continue;
                unsigned shade = white[i] * (cover < span ? cover : span) / span;
                tile[py * BOOT_SPINNER_SIZE + px] = shade * 0x010101u;
            }
        }
    }
}
#endif
