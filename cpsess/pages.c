// Which page of the home screen CarPlay shows, read from the picture: the row of dots below the icons, one for each
// page. The iPhone does not tell it. An app has no such dots. Included by live.c.
//
// Copyright (c) 2026 ewblom. Licence: GPL-3.0, see the file LICENSE. Sources of others: THIRD_PARTY_NOTICES.md.

// in pixels of the picture; the iPhone uses the same sizes in every picture
#define SIDEBAR     96  // the bar with the time and the home button
#define DOTS_UP     20  // from the lower edge to the middle of the dots
#define DOTS_APART  277 // tenths of a pixel
#define DOT_CLEAR   12  // so much brighter or darker than what is around it
#define DOTS_MOST   12
#define HOME_BUTTON 50 // from the left and from the lower edge

static struct {
    u32 count, now, most; // 0 = no home screen; the first page is 1. most: of all pictures so far
} pages;

static i32 spot(const Picture *p, i32 x, i32 y) {
    const u8 *a = p->y + (y - 1) * p->stride + x - 1;
    i32 i, sum = 0;
    for (i = 0; i < 3; ++i, a += p->stride) {
        sum += a[0] + a[1] + a[2];
    }
    return sum / 9;
}

// By how much does a dot at this place differ from all four sides? 0 = there is no dot
static i32 dot(const Picture *p, i32 x, i32 y) {
    static const i32 SIDES[4][2] = {{-14, 0}, {14, 0}, {0, -13}, {0, 13}};
    i32 i, d, least = 0, here = spot(p, x, y);
    for (i = 0; i < 4; ++i) {
        d = here - spot(p, x + SIDES[i][0], y + SIDES[i][1]);
        if ((d < 0 ? -d : d) < DOT_CLEAR || (i && (d < 0) != (least < 0))) {
            return 0;
        }
        if (!i || (d < 0 ? d > least : d < least)) {
            least = d;
        }
    }
    return least;
}

// The dots stand around the middle of the part beside the bar: an odd number has one there, an even number two beside
// it.
static void pages_look(const Picture *p) {
    i32 middle = (p->w + SIDEBAR) / 2, y = p->h - DOTS_UP, first, k, side, d, sign, best, second, at, count;
    for (first = 0; first < 2; ++first) {
        best = second = at = count = sign = 0;
        for (k = first; k < DOTS_MOST; k += 2) {
            i32 found[2];
            for (side = 0; side < 2; ++side) {
                d = dot(p, middle + (side ? k : -k) * DOTS_APART / 20, y);
                sign = sign ? sign : d;
                found[side] = (d < 0) == (sign < 0) ? (d < 0 ? -d : d) : 0;
            }
            if (!found[0] || !found[1]) {
                break;
            }
            count = k + 1;
            for (side = k ? 0 : 1; side < 2; ++side) {
                if (found[side] > best) {
                    second = best;
                    best = found[side];
                    at = side ? k : -k;
                } else if (found[side] > second) {
                    second = found[side];
                }
            }
        }
        if (count > 1) {
            // while one page slides away two dots can look the same: then the last answer stays
            if (best * 2 > second * 3 || count != (i32)pages.count) {
                pages.now = (u32)(at + count - 1) / 2 + 1;
            }
            pages.count = (u32)count;
            pages.most = pages.count > pages.most ? pages.count : pages.most;
            return;
        }
    }
    pages.count = pages.now = 0;
}
