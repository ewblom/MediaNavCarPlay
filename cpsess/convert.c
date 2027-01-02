// The chip turns the decoded picture into the colours of the screen, so that the processor need not.
//
// Part of cplive.c, inside live.c, after layer.c. The Au1300 has a unit for this ("MAE back end", ITE1:). It reads the
// three planes of a picture and writes 16 bit pixels, while the decoder already works on the next picture. The request
// has the layout that the driver of the unit takes. The numbers for the colours are our own: full range, BT.601, like
// colour_block. The chip takes the four bytes of a word in the other order than the processor. So it does not read the
// pictures of the decoder, but a copy with the bytes changed, and only blocks that changed are copied again. Nothing is
// taken for granted: before the iPhone is there, one test picture goes through the chip and is compared with our own
// conversion. Is it wrong, too late or missing, everything stays as it was without the chip.
//
// The chip can also enlarge. Then the iPhone may send a smaller picture, which the decoder finishes sooner. A second
// test picture shows whether that works, first with a sharp filter, then with a soft one.
//
// shortcut: the driver has no lock and waits without a limit, and the reversing camera uses it too. After a camera was
// seen once, the chip is not used again until the program ends. A conversion that runs at the very moment when the
// camera starts could still disturb it. Look for a setting that tells whether a camera is fitted before this goes to
// cars that have one.
//
// Copyright (c) 2026 ewblom. Licence: GPL-3.0, see the file LICENSE. Sources of others: THIRD_PARTY_NOTICES.md.

#define CONVERT_RUN   0x232008u
#define CONVERT_MAGIC 0x050903A0u
#define CONVERT_565   0x408u
#define CONVERT_LATE  1000u /* ms for one picture. It should take a few, but a short hold-up of the unit is no fault */
#define LINE          800u  /* the lines of the copy */
#define LINE_COLOUR   416u
#define COPY_BYTES    (LINE * HEIGHT + LINE_COLOUR * HEIGHT)
#define SMALL_W       640u /* 16 pixels become 20, so every block still covers whole pixels */
#define SMALL_H       384u

typedef struct {
    u32 magic, flags, scale_x, scale_y, unused;
    u32 filter[6][32];
    // what brightness, blue and red add to red, green and blue; then three constants and one that stays 0
    u32 red[3], green[3], blue[3], add[4];
    u32 format, size, y, line_y, u, line_u, v, line_v;
    u32 out_format, out_height, out, out_line;
    u32 empty[10];
} Convert;

typedef char ConvertSize[sizeof(Convert) == 0x3A0 ? 1 : -1];

static struct {
    HANDLE dev, thread, work, done;
    Pool m; // the copy
    u8 *y, *u, *v;
    u32 ids[BLOCKS]; // which blocks are in the copy. The decoder counts from 1, so at first none
    volatile u32 on, busy, stop;
    u32 back, error, swapped, wrong[2], checked, got[4], expected[4], t_test, n, took, most, waited;
    u32 w, h;         // the size of the picture in the copy
    u32 test;         // the next one is a test picture: always into the first half, and it is not shown
    u32 soft;         // the filter
    volatile u32 big; // enlarging works
    u32 direct_n, direct_t, copied_n,
        copied_t; // pictures read where they are, copied ones, and what the processor spent on them
    u32 direct, y_at,
        uv_at; // not 0: the setting with which the chip reads the picture where the video chip drew it, and the place
    u32 off[2], off_edge[2]; // what was wrong while enlarging, with the sharp and the soft filter
} convert;

// not 0: the chip is not used again until the program ends, and why
static u32 convert_never;

// source pixels for one on the screen, 16.16. The last two bits stay 0 and the value is a little too large, as the
// maker of the chip does it
static u32 ratio(u32 from, u32 to) {
    u32 r = (from << 16) / to;
    return r & 0xFFFF ? (r + 4) & ~3u : r;
}

// Four weights with the sum 64 for the place k/32 between the second and the third pixel. sharp: a cubic curve
// (Catmull-Rom), whose outer weights are below 0
static u32 weights(u32 k, int sharp) {
    i32 t = (i32)k, a, c, d;
    if (!k) {
        return 1u << 16 | 63u << 8;
    }
    if (!sharp) {
        return 2 * k << 16 | (64 - 2 * k) << 8;
    }
    // 64 / 2 / 32^3 = 1 / 1024
    a = -(t * (32 - t) * (32 - t) + 512) / 1024;
    d = -(t * t * (32 - t) + 512) / 1024;
    c = (t * (1024 + 4 * 32 * t - 3 * t * t) + 512) / 1024;
    return (u32)d << 24 | ((u32)c & 255) << 16 | ((u32)(64 - a - c - d) & 255) << 8 | ((u32)a & 255);
}

// The sharp filter goes a little below black and above white, and the chip does not stop there: black becomes white.
// So the brightness is copied as 5/8 of itself + 48, which leaves room for the worst picture, and the matrix for the
// colours stretches it again. There the chip does stop at black and white.
static int sharp(void) {
    return convert.w < WIDTH && !convert.soft && !convert.direct;
}

// Two pixels, but less of the farther one than halfway between them: nearly as sharp as the curve, and never beyond
// black or white
static u32 weights_steep(u32 k) {
    i32 s = ((i32)k - 16) * 3 + 32; // 1.5 times as steep, 64 = 1
    s = s < 0 ? 0 : s > 64 ? 64 : s;
    return s == 0 ? 1u << 16 | 63u << 8 : s == 64 ? 63u << 16 | 1u << 8 : (u32)s << 16 | (u32)(64 - s) << 8;
}

// four pixels at once. One more than 48: about what is lost by rounding down
static u32 squeezed(u32 x) {
    return (x >> 1 & 0x7F7F7F7F) + (x >> 3 & 0x1F1F1F1F) + 0x31313131;
}

// The copy through the chip.
static void convert_run(u32 out) {
    static Convert q;
    i32 room = sharp() ? 1229 : 0; // 48 * 8/5, 16 = 1
    u32 i, k, away = convert.m.physical - (u32)convert.m.at;
    DWORD got;
    memset(&q, 0, sizeof q);
    q.magic = CONVERT_MAGIC;
    q.scale_x = ratio(convert.w, WIDTH);
    q.scale_y = ratio(convert.h, HEIGHT);
    // Without enlarging the brightness is always at the first place and stays as it is, the colours have half the size
    // and are mixed from two neighbours. Never 64 itself: the factory uses at most 58, and nobody knows whether the
    // field is large enough
    for (i = 0; i < 6; ++i) {
        for (k = 0; k < 32; ++k) {
            q.filter[i][k] = i < 2 && convert.direct ? weights_steep(k) : weights(k, i < 2 && sharp());
        }
    }
    // 1024 = 1, bit 12 = less than nothing
    q.red[0] = q.green[0] = q.blue[0] = room ? 1638 : 0x400;
    q.red[2] = 1436;           // 1.402
    q.green[1] = 0x1000 | 352; // -0.344
    q.green[2] = 0x1000 | 731; // -0.714
    q.blue[1] = 1815;          // 1.772
    // 16 = 1, 16 bits with a sign: the colours have their middle at 128
    q.add[0] = (u32)(-2872 - room) & 0xFFFF;
    q.add[1] = (u32)(2166 - room) & 0xFFFF;
    q.add[2] = (u32)(-3630 - room) & 0xFFFF;
    q.size = convert.h << 16 | convert.w;
    q.y = (u32)convert.y + away;
    q.u = (u32)convert.u + away;
    q.v = (u32)convert.v + away;
    q.line_y = LINE;
    q.line_u = q.line_v = LINE_COLOUR;
    if (convert.direct) {
        q.format = convert.direct;
        q.y = convert.y_at;
        q.u = convert.uv_at;
        q.v = convert.uv_at + 1;
        q.line_y = q.line_u = q.line_v = 1024;
    }
    q.out_format = CONVERT_565;
    q.out_height = HEIGHT;
    q.out = out;
    q.out_line = WIDTH * 2;
    DeviceIoControl(convert.dev, CONVERT_RUN, &q, sizeof q, NULL, 0, &got, NULL);
}

static DWORD convert_thread(void *x) {
    u32 address[3] = {LAYER, 0, 0}, t;
    CeSetThreadPriority(CE_CURTHREAD, 250);
    for (;;) {
        // a wait that fails: the chip answered after this session was given up, and the event is gone
        if (WaitForSingleObject(convert.work, 0xFFFFFFFFu) || convert.stop) {
            return 0;
        }
        t = ticks();
        if (convert.test) {
            convert_run(layer_state.m.physical);
            convert.t_test = ticks() - t;
            SetEvent(convert.done);
            continue;
        }
        // into the half that is not on the screen, then the two change places
        convert.back ^= 1;
        address[2] = layer_state.m.physical + convert.back * LAYER_BYTES;
        convert_run(address[2]);
        layer_ask(LAYER_ADDRESS, address, sizeof address);
        t = us(ticks() - t);
        ++convert.n;
        convert.took += t;
        convert.most = t > convert.most ? t : convert.most;
        if (layer_state.use) {
            layer_state.filled = 1;
        }
        convert.busy = 0;
        SetEvent(convert.done);
    }
}

// The test picture. Neighbours differ enough to see when they change places, in the brightness and the colours.
static u8 test_y(u32 x, u32 y) {
    return (u8)(40 + (x * 53 + y * 13) % 176);
}

static u8 test_colour(u32 x, u32 y) {
    x = (x + y / 80 * 3) % 8;
    return (u8)(112 + 8 * (x < 4 ? x : 8 - x));
}

static void convert_paint(void) {
    u32 x, k;
    for (k = 0; k < HEIGHT; ++k) {
        for (x = 0; x < WIDTH; ++x) {
            convert.y[k * LINE + (x ^ 3)] = test_y(x, k);
        }
    }
    for (k = 0; k < HEIGHT / 2; ++k) {
        for (x = 0; x < WIDTH / 2; ++x) {
            convert.u[k * LINE_COLOUR + (x ^ 3)] = test_colour(x, k);
            convert.v[k * LINE_COLOUR + (x ^ 3)] = test_colour(x + 2, k);
        }
    }
}

static u32 apart(u32 a, u32 b) {
    return a > b ? a - b : b - a;
}

// Counts the pixels that differ by more than rounding, as they are and with neighbours changed. The chip mixes the
// colours of two neighbours, we do not. That is up to two steps of 32.
static void convert_compare(const u16 *got) {
    static u16 tile[256];
    static u8 y[256], u[64], v[64];
    Picture p;
    u32 bx, by, i, k, a, b;
    memset(&p, 0, sizeof p);
    p.y = y;
    p.u = u;
    p.v = v;
    p.stride = 16;
    p.cstride = 8;
    for (by = 1; by < HEIGHT / 16; by += 5) {
        for (bx = 2; bx < WIDTH / 16; bx += 4) {
            for (i = 0; i < 256; ++i) {
                y[i] = test_y(bx * 16 + i % 16, by * 16 + i / 16);
            }
            for (i = 0; i < 64; ++i) {
                u[i] = test_colour(bx * 8 + i % 8, by * 8 + i / 8);
                v[i] = test_colour(bx * 8 + i % 8 + 2, by * 8 + i / 8);
            }
            colour_block(&p, 0, 0, tile, 32);
            for (i = 0; i < 256; ++i) {
                b = tile[i];
                for (k = 0; k < 2; ++k) {
                    a = got[(by * 16 + i / 16) * WIDTH + bx * 16 + (i % 16 ^ k)];
                    convert.wrong[k] +=
                        apart(a >> 11, b >> 11) > 3 || apart(a >> 5 & 63, b >> 5 & 63) > 6 || apart(a & 31, b & 31) > 3;
                }
                // the first four pixels tell in which order the chip reads and writes, if it is another one
                if (convert.checked < 4) {
                    convert.got[convert.checked] = got[by * 16 * WIDTH + bx * 16 + i];
                    convert.expected[convert.checked] = b;
                }
                ++convert.checked;
            }
        }
    }
}

// One colour for each block. The numbers have no common step with the size, so blocks that moved are noticed. Four rows
// are black and white in turn: there a filter goes furthest beyond both.
#define EXTREME(by) ((by) >= 8 && (by) < 12)

static u32 tone(u32 bx, u32 by, u32 what) {
    if (EXTREME(by)) {
        return what ? 128 : (bx + by) % 2 * 255;
    }
    return what ? 88 + (bx * 5 + by * 3 + what * 7) % 11 * 8 : 60 + (bx * 7 + by * 11) % 17 * 8;
}

static void convert_paint_blocks(void) {
    u32 x, k;
    for (k = 0; k < SMALL_H; ++k) {
        for (x = 0; x < SMALL_W; ++x) {
            u32 v = tone(x / 16, k / 16, 0);
            convert.y[k * LINE + (x ^ 3)] = (u8)(convert.soft ? v : squeezed(v));
        }
    }
    for (k = 0; k < SMALL_H / 2; ++k) {
        for (x = 0; x < SMALL_W / 2; ++x) {
            convert.u[k * LINE_COLOUR + (x ^ 3)] = (u8)tone(x / 8, k / 8, 1);
            convert.v[k * LINE_COLOUR + (x ^ 3)] = (u8)tone(x / 8, k / 8, 2);
        }
    }
}

// Each block must cover its 20 x 20 pixels. Near the seams the colours are mixed, so only the middle counts, and the
// outer edges of the picture, where a size that is one pixel too small would show.
static void convert_compare_blocks(const u16 *got, u32 *wrong, u32 *edge) {
    static u16 tile[256];
    static u8 y[256], u[64], v[64];
    Picture p;
    u32 px, py, a, b, bad;
    memset(&p, 0, sizeof p);
    p.y = y;
    p.u = u;
    p.v = v;
    p.stride = 16;
    p.cstride = 8;
    *wrong = *edge = 0;
    for (py = 0; py < HEIGHT; py += 20) {
        for (px = 0; px < WIDTH; px += 20) {
            u32 i, x, k;
            memset(y, (i32)tone(px / 20, py / 20, 0), sizeof y);
            memset(u, (i32)tone(px / 20, py / 20, 1), sizeof u);
            memset(v, (i32)tone(px / 20, py / 20, 2), sizeof v);
            colour_block(&p, 0, 0, tile, 32);
            b = tile[0];
            for (i = 0; i < 27; ++i) {
                // 16 in the middle, then one line at the right and one at the bottom of the picture
                x = i < 16 ? px + 8 + i % 4 : i < 20 ? px + 19 : px + 8 + i % 4;
                k = i < 16 ? py + 8 + i / 4 : i < 20 ? py + 8 + i % 4 : py + 19;
                // then three where black and white are neighbours, one pixel before they are mixed
                if (i >= 24) {
                    x = px + (i == 25 ? 10 : 18);
                    k = py + (i == 24 ? 10 : 18);
                }
                if ((i >= 16 && i < 20 && x != WIDTH - 1) || (i >= 20 && i < 24 && k != HEIGHT - 1) ||
                    (i >= 24 && (!EXTREME(py / 20) || !EXTREME(py / 20 + 1) || x > WIDTH - 20))) {
                    continue;
                }
                a = got[k * WIDTH + (x ^ convert.swapped)];
                bad = apart(a >> 11, b >> 11) > 1 || apart(a >> 5 & 63, b >> 5 & 63) > 2 || apart(a & 31, b & 31) > 1;
                *(i < 16 || i >= 24 ? wrong : edge) += bad;
            }
        }
    }
}

// The test picture through the chip. 0 = no answer
static int convert_try(u32 w, u32 h) {
    convert.w = w;
    convert.h = h;
    // this also forgets what the processor had read of the result before
    CacheRangeFlush(convert.y, COPY_BYTES, WRITE_BACK);
    CacheRangeFlush(layer_state.m.at, LAYER_BYTES * 2, WRITE_BACK);
    SetEvent(convert.work);
    return !WaitForSingleObject(convert.done, CONVERT_LATE);
}

// After the layer has its memory: may the chip make the colours?
static void convert_start(void) {
    static const u32 REGIONS[] = {0, 2};
    memset(&convert, 0, sizeof convert);
    if (convert_never || !pool_take(&convert.m, COPY_BYTES, REGIONS)) {
        convert.error = convert_never ? convert_never : 1;
        return;
    }
    convert.y = convert.m.at;
    convert.u = convert.y + LINE * HEIGHT;
    convert.v = convert.u + LINE_COLOUR * HEIGHT / 2;
    convert.dev = CreateFileW(L"ITE1:", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0x80, NULL);
    if (convert.dev == INVALID_HANDLE_VALUE) {
        convert.error = 2;
        return;
    }
    convert_paint();
    convert.test = 1;
    convert.work = CreateEventW(NULL, FALSE, FALSE, NULL);
    convert.done = CreateEventW(NULL, FALSE, FALSE, NULL);
    convert.thread = CreateThread(NULL, 65536, convert_thread, NULL, 0x10000, NULL);
    if (!convert.thread || !convert_try(WIDTH, HEIGHT)) {
        convert.error = convert_never = 3;
        return;
    }
    convert_compare((const u16 *)layer_state.m.at);
    convert.swapped = convert.wrong[1] < convert.wrong[0];
    if (convert.wrong[convert.swapped] * 100 > convert.checked) {
        convert.error = 4;
        return;
    }
    for (; convert.soft < 2 && !convert.big; convert.soft += !convert.big) {
        convert_paint_blocks();
        if (!convert_try(SMALL_W, SMALL_H)) {
            convert.error = convert_never = 3;
            return;
        }
        convert_compare_blocks((const u16 *)layer_state.m.at, &convert.off[convert.soft],
                               &convert.off_edge[convert.soft]);
        // a wrong line at the edge is only reported: the picture can still be used
        convert.big = convert.off[convert.soft] * 100 <= SMALL_W / 16 * (SMALL_H / 16) * 16;
    }
    convert.w = convert.test = 0; // the first real picture brings its size
    convert.on = 1;
}

typedef u32 __attribute__((may_alias)) Word;

// A part of a picture with the bytes of each word changed. w: in words
static __attribute__((always_inline)) inline void turned(u8 *to, u32 to_line, const u8 *from, u32 from_line, u32 w,
                                                         u32 h, int squeeze) {
    u32 i, x;
    for (; h; --h, to += to_line, from += from_line) {
        for (i = 0; i < w; ++i) {
            x = ((const Word *)from)[i];
            if (squeeze) {
                x = squeezed(x);
            }
            x = (x & 0x00FF00FF) << 8 | (x >> 8 & 0x00FF00FF);
            ((Word *)to)[i] = x << 16 | x >> 16;
        }
    }
}

// Blue and red come in turn. w: words of each colour
static __attribute__((always_inline)) inline void turned_apart(u8 *u, u8 *v, const u8 *from, u32 from_line, u32 w) {
    u32 i, h, a, b;
    for (h = 8; h; --h, u += LINE_COLOUR, v += LINE_COLOUR, from += from_line) {
        for (i = 0; i < w; ++i) {
            a = ((const Word *)from)[2 * i];
            b = ((const Word *)from)[2 * i + 1];
            ((Word *)u)[i] = a << 24 | (a & 0xFF0000) | (b << 8 & 0xFF00) | (b >> 16 & 255);
            ((Word *)v)[i] = (a << 16 & 0xFF000000) | (a >> 8 & 0xFF0000) | (b & 0xFF00) | b >> 24;
        }
    }
}

// n: how many blocks next to each other. A constant at each call, so that every loop has a fixed length
static __attribute__((always_inline)) inline void blocks_turned(const Picture *p, u32 x, u32 y, u32 n, int squeeze) {
    u32 stride = (u32)p->stride, cstride = (u32)p->cstride, k = y * 16 * LINE + x * 16;
    const u8 *from = p->y + y * 16 * stride + x * 16;
    if (squeeze) {
        turned(convert.y + k, LINE, from, stride, 4 * n, 16, 1);
    } else {
        turned(convert.y + k, LINE, from, stride, 4 * n, 16, 0);
    }
    k = y * 8 * LINE_COLOUR + x * 8;
    if (p->uv) {
        turned_apart(convert.u + k, convert.v + k, p->uv + y * 8 * stride + x * 16, stride, 2 * n);
        return;
    }
    turned(convert.u + k, LINE_COLOUR, p->u + y * 8 * cstride + x * 8, cstride, 2 * n, 8, 0);
    turned(convert.v + k, LINE_COLOUR, p->v + y * 8 * cstride + x * 8, cstride, 2 * n, 8, 0);
}

static u32 share_physical(const u8 *at);

static void convert_picture(const Picture *p) {
    u32 t = ticks(), x, y, top = HEIGHT / 16, end = 0, k, wide = (u32)p->w / 16;
    int squeeze;
    while (convert.busy) {
        if (WaitForSingleObject(convert.done, CONVERT_LATE)) {
            // the pixels of the chip and ours may lie the other way round: from now on through the window
            convert.error = convert_never = 5;
            layer_state.error = 5;
            return;
        }
    }
    convert.waited += us(ticks() - t);
    t = ticks();
    if (convert.w != (u32)p->w || convert.h != (u32)p->h) {
        convert.w = (u32)p->w;
        convert.h = (u32)p->h;
        memset(convert.ids, 0, sizeof convert.ids);
    }
    if (convert.direct) {
        // what the processor added to the picture has to be in the memory. Nothing is copied
        k = 1024 * (u32)p->h;
        CacheRangeFlush((u8 *)((u32)p->y & ~1023u), k, WRITE_BACK);
        CacheRangeFlush((u8 *)((u32)p->uv & ~1023u), k / 2, WRITE_BACK);
        convert.y_at = share_physical(p->y);
        convert.uv_at = share_physical(p->uv);
        t = us(ticks() - t);
        draw.convert += t;
        ++convert.direct_n;
        convert.direct_t += t;
        convert.busy = 1;
        SetEvent(convert.work);
        return;
    }
    squeeze = sharp();
    for (y = 0; y < convert.h / 16; ++y) {
        const u32 *now = p->ids + y * wide;
        u32 *was = convert.ids + y * wide;
        for (x = 0; x < wide; ++x) {
            if (now[x] == was[x]) {
                continue;
            }
            was[x] = now[x];
            top = top < y ? top : y;
            end = y + 1;
            // two blocks share the lines of the cache: together they take 38% less time on the unit
            if (!(x & 1) && x + 1 < wide && now[x + 1] != was[x + 1]) {
                was[x + 1] = now[x + 1];
                blocks_turned(p, x++, y, 2, squeeze);
                draw.blocks += 2;
            } else {
                blocks_turned(p, x, y, 1, squeeze);
                ++draw.blocks;
            }
        }
    }
    if (end) {
        k = end - top;
        CacheRangeFlush(convert.y + top * 16 * LINE, k * 16 * LINE, WRITE_BACK);
        CacheRangeFlush(convert.u + top * 8 * LINE_COLOUR, k * 8 * LINE_COLOUR, WRITE_BACK);
        CacheRangeFlush(convert.v + top * 8 * LINE_COLOUR, k * 8 * LINE_COLOUR, WRITE_BACK);
    }
    t = us(ticks() - t);
    draw.convert += t;
    ++convert.copied_n;
    convert.copied_t += t;
    convert.busy = 1;
    SetEvent(convert.work);
}

// After the decoder has ended. 0 = the chip never answered: then its memory must stay where it is.
static int convert_end(void) {
    convert.on = 0;
    convert.stop = 1;
    if (convert.thread) {
        SetEvent(convert.work);
        if (WaitForSingleObject(convert.thread, CONVERT_LATE)) {
            return 0;
        }
        CloseHandle(convert.thread);
    }
    if (convert.work) {
        CloseHandle(convert.work);
        CloseHandle(convert.done);
    }
    if (convert.dev && convert.dev != INVALID_HANDLE_VALUE) {
        CloseHandle(convert.dev);
    }
    return 1;
}

static void convert_report(void) {
    u32 i;
    rpt_s(convert.on ? "colours made by the chip" : "colours made by the processor");
    rpt_s(", reason ");
    rpt_u(convert.error);
    rpt_s("; test: wrong pixels ");
    rpt_u(convert.wrong[0]);
    rpt_s(", with neighbours changed ");
    rpt_u(convert.wrong[1]);
    rpt_s(" of ");
    rpt_u(convert.checked);
    rpt_s(", the first four");
    for (i = 0; i < 4; ++i) {
        rpt_s(" ");
        rpt_x(convert.got[i]);
        rpt_s("/");
        rpt_x(convert.expected[i]);
    }
    ms1(", in ", us(convert.t_test));
    rpt_s(" ms; pictures ");
    rpt_u(convert.n);
    ms1(", each ", convert.n ? convert.took / convert.n : 0);
    ms1(" ms, longest ", convert.most);
    ms1(", the decoder waited ", convert.waited);
    rpt_s(" ms");
    rpt_nl();
    rpt_s(convert.big ? convert.soft ? "enlarging: works, soft filter" : "enlarging: works, sharp filter"
                      : "enlarging: does not work");
    rpt_s("; wrong with the sharp filter ");
    rpt_u(convert.off[0]);
    rpt_s(" and at the edges ");
    rpt_u(convert.off_edge[0]);
    rpt_s(", with the soft one ");
    rpt_u(convert.off[1]);
    rpt_s(" and ");
    rpt_u(convert.off_edge[1]);
    rpt_nl();
}
