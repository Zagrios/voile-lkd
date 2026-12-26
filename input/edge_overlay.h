/* The overlay owns input while visible. Keep the USB report ID, sequence,
 * timing and battery status. Suppress controls, motion and touch contacts. */
#ifndef EDGE_OVERLAY_H
#define EDGE_OVERLAY_H
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

static inline void edge_visible_report(uint8_t dst[64], const uint8_t src[64], bool overlay)
{
    memcpy(dst, src, 64);
    if (!overlay) return;
    memset(dst + 1, 128, 4);
    dst[5] = dst[6] = 0;
    dst[8] = 8; /* D-pad centred, face buttons up */
    memset(dst + 9, 0, 3);
    memset(dst + 16, 0, 12);
    memset(dst + 33, 0, 8); /* hide both contact IDs and coordinates */
    dst[33] = dst[37] = 0x80; /* no active touches */
}
#endif
