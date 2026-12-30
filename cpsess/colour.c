// The colours of the screen: brightness, blue and red (YCbCr, full range, BT.601) to RGB 5:6:5.
//
// Compiled on its own, with the options of the decoder. This runs for every changed pixel, so two pixels are computed
// at once: each has one half of a register. What blue and red add to a pixel comes from tables, there for both halves.
// 1.402, 1.772, 0.344 and 0.714 are the factors of BT.601, times 65536.
//
// Copyright (c) 2026 ewblom. Licence: GPL-3.0, see the file LICENSE. Sources of others: THIRD_PARTY_NOTICES.md.

#include "wince.h"
#include "colour.h"

#define BOTH    0x10001u
#define ROUND   32768
#define OUTSIDE 0xFF00FF00u           // a bit here: the colour of one of the two is below 0 or above 255
#define KEEP(n) __asm__("" : "+r"(n)) // the compiler may not compute this constant again for each pixel
#define BLOCK   16

static struct {
    u32 blue, green;
} from_blue[256];

static struct {
    u32 red, green;
} from_red[256];

void colour_start(void) {
    int i;
    for (i = 0; i < 256; ++i) {
        int c = i - 128;
        from_blue[i].blue = (u32)((116130 * c + ROUND) >> 16) * BOTH;
        from_blue[i].green = (u32)((-22554 * c) >> 16) * BOTH;
        from_red[i].red = (u32)((91881 * c + ROUND) >> 16) * BOTH;
        from_red[i].green = (u32)((-46802 * c + ROUND) >> 16) * BOTH;
    }
}

static u32 clip(int v) {
    return v < 0 ? 0 : v > 255 ? 255 : (u32)v;
}

static u32 one_pixel(int light, u32 red, u32 green, u32 blue) {
    return clip(light + (i16)red) >> 3 << 11 | clip(light + (i16)green) >> 2 << 5 | clip(light + (i16)blue) >> 3;
}

// The slow way, for about one pair in twenty
static __attribute__((noinline)) u32 clipped(u32 light, u32 red, u32 green, u32 blue) {
    return one_pixel((int)(light & 255), red, green, blue) | one_pixel((int)(light >> 16), red, green, blue) << 16;
}

void colour_block(const Picture *p, int x, int y, void *screen, int line) {
    const u8 *light = p->y + y * BLOCK * p->stride + x * BLOCK;
    const u8 *blue = p->u + y * BLOCK / 2 * p->cstride + x * BLOCK / 2;
    const u8 *red = p->v + y * BLOCK / 2 * p->cstride + x * BLOCK / 2;
    u8 *to = (u8 *)screen + y * BLOCK * line + x * BLOCK * 2;
    u32 outside = OUTSIDE, five = 0x00F800F8u, six = 0x00FC00FCu, low_five = 0x001F001Fu;
    int row, i, k;
    KEEP(outside);
    KEEP(five);
    KEEP(six);
    KEEP(low_five);
    // two lines and two columns share one blue and one red
    for (row = 0; row < BLOCK / 2; ++row) {
        u32 *first = (u32 *)to, *second = (u32 *)(to + line);
        u32 waiting[BLOCK / 2]; // the second line, so that each line goes to memory in one piece
        for (i = 0; i < BLOCK / 2; ++i) {
            u32 add_red = from_red[red[i]].red, add_blue = from_blue[blue[i]].blue;
            u32 add_green = from_blue[blue[i]].green + from_red[red[i]].green;
            const u8 *at = light + 2 * i;
            for (k = 0; k < 2; ++k, at += p->stride) {
                u32 two = at[0] | (u32)at[1] << 16, r = two + add_red, g = two + add_green, b = two + add_blue, out;
                if (__builtin_expect((r | g | b) & outside, 0)) {
                    out = clipped(two, add_red, add_green, add_blue);
                } else {
                    out = (r & five) << 8 | (g & six) << 3 | (b >> 3 & low_five);
                }
                *(k ? &waiting[i] : &first[i]) = out;
            }
        }
        for (i = 0; i < BLOCK / 2; ++i) {
            second[i] = waiting[i];
        }
        light += 2 * p->stride;
        blue += p->cstride;
        red += p->cstride;
        to += 2 * line;
    }
}
