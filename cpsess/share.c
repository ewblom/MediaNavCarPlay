// The video chip draws the blocks that come from earlier pictures, while the processor reads the next picture.
//
// Part of cplive.c, inside live.c, after layer.c.
// A thread of its own waits for the chip, so that the decoder can read the next picture meanwhile. The chip only works
// on memory from its pool. When it fails or draws something wrong, the decoder makes that picture itself and goes on
// without the chip.
//
// Copyright (c) 2026 ewblom. Licence: GPL-3.0, see the file LICENSE. Sources of others: THIRD_PARTY_NOTICES.md.

#define SHARE_DRAW 0x232010u
#define SHARE_LATE 1000u // ms
#define SHARE_STOPPED \
    250000u             // microseconds: an answer as late as this means that the chip was stopped, whatever it says
#define SHARE_STOPS  8u // so often in one session, then it is enough
#define SHARE_BESIDE 262144u // the work area of the chip

typedef struct {
    u32 magic, flags, map, y, u, lines, size, qp, border, codec, filter, unknown, scratch, scratch_size, zero[3], v;
    u32 time[2];
} ShareDraw;

typedef char ShareDrawSize[sizeof(ShareDraw) == 80 ? 1 : -1];

static u32 per(u32 sum, u32 n);
static void ready(u32 came, u32 phone, u32 t);

static struct {
    HANDLE dev, thread, go, done;
    Pool m;
    ChipWork work;
    ShareDraw q;
    volatile u32 busy, stop, good;
    u32 direct_wrong[2], blocks_wrong, edge_wrong, stops, last, together, stops_together, over_20, over_50,
        with; // with: the other chip worked at the same time
    u32 on, off, error, n, took, most, t_wait, waits, waited_most, apart, picture, bytes;
} share;

static u32 share_never; // it failed, or the camera needs the chips: not again until the program ends

static u32 share_physical(const u8 *at) {
    return share.m.physical + (u32)(at - share.m.at);
}

static DWORD share_thread(void *x) {
    DWORD got;
    u32 t, with, pictures;
    CeSetThreadPriority(CE_CURTHREAD, 250);
    for (;;) {
        if (WaitForSingleObject(share.go, 0xFFFFFFFFu) || share.stop) {
            return 0;
        }
        t = ticks();
        with = convert.busy;
        pictures = convert.n;
        share.good = DeviceIoControl(share.dev, SHARE_DRAW, &share.q, sizeof share.q, NULL, 0, &got, NULL) != 0;
        t = us(ticks() - t);
        ++share.n;
        share.took += t;
        share.last = t;
        share.with = with || convert.busy || convert.n != pictures;
        share.together += share.with;
        share.over_20 += t > 20000;
        share.over_50 += t > 50000;
        share.most = t > share.most ? t : share.most;
        share.busy = 0;
        SetEvent(share.done);
    }
}

static void share_draw(u32 w, u32 h, u32 map, u32 picture) {
    ShareDraw *q = &share.q;
    memset(q, 0, sizeof *q);
    share.picture = picture;
    share.bytes = 1024 * (h * 24 + 144);
    q->magic = 0x04050050;
    q->map = share.m.physical + map;
    q->y = share.m.physical + picture;
    q->u = q->y + 1024 * (h * 16 + 96);
    q->v = q->u + 1;
    q->lines = 1024u << 14 | 1024;
    q->size = h << 9 | w;
    q->border = 0xA00;
    q->codec = 0x20;
    q->filter = 8;
    q->unknown = 0x40001;
    q->scratch = share.m.physical + share.work.size;
    q->scratch_size = w * 2;
    // everything that the processor wrote goes to the memory, and it forgets what it had read of the new picture
    CacheRangeFlush(share.m.at, share.m.size, WRITE_BACK);
    share.busy = 1;
    SetEvent(share.go);
}

static int share_wait(void) {
    u32 t = ticks(), late = 0;
    while (share.busy && !late) {
        late = WaitForSingleObject(share.done, SHARE_LATE) != 0;
    }
    t = us(ticks() - t);
    share.t_wait += t;
    share.waits += t > 200;
    share.waited_most = t > share.waited_most ? t : share.waited_most;
    if (late && share.busy) {
        share.error = share_never = 5;
        return 0;
    }
    CacheRangeFlush(share.m.at + share.picture, share.bytes, WRITE_BACK);
    if (share.good && share.last >= SHARE_STOPPED) {
        share.stops_together += share.with;
        if (++share.stops < SHARE_STOPS) {
            return -1;
        }
        share.error = 11;
        return 0;
    }
    share.error = share.good ? share.error : 6;
    return share.good ? 1 : 0;
}

// The other chip does not answer. Its pixels and ours lie the other way round: from now on through the window
static void direct_stuck(void) {
    convert.direct = 0;
    convert.error = convert_never = 5;
    layer_state.error = 5;
}

static void lay(u32 x, u32 y, u32 light, u32 blue, u32 red) {
    u8 *at = share.m.at + 1024 * (48 + y) + 24 + x, *c = share.m.at + 1024 * (576 + 24 + y / 2) + 24 + (x & ~1u);
    *at = (u8)light;
    c[0] = (u8)blue;
    c[1] = (u8)red;
}

// Can the other chip read a picture where it is? First pixels that all differ, in both orders of the bytes, then the
// blocks for the enlarging
static void share_direct(void) {
    static const u32 FORMATS[] = {
        0x402, 0x002}; // blue and red in turn, with and without the bytes of a word the other way round
    u32 i, x, y, wrong[2], checked = convert.checked;
    memcpy(wrong, convert.wrong, sizeof wrong);
    convert.y_at = share.m.physical + 1024 * 48 + 24;
    convert.uv_at = share.m.physical + 1024 * (576 + 24) + 24;
    for (y = 0; y < HEIGHT; ++y) {
        for (x = 0; x < WIDTH; ++x) {
            lay(x, y, test_y(x, y), test_colour(x / 2, y / 2), test_colour(x / 2 + 2, y / 2));
        }
    }
    CacheRangeFlush(share.m.at, share.m.size, WRITE_BACK);
    convert.test = 1;
    for (i = 0; i < 2 && !convert.direct; ++i) {
        convert.direct = FORMATS[i];
        convert.wrong[0] = convert.wrong[1] = 0;
        convert.checked = 4; // the first four pixels stay those of the test before
        if (!convert_try(WIDTH, HEIGHT)) {
            direct_stuck();
            return;
        }
        convert_compare((const u16 *)layer_state.m.at);
        share.direct_wrong[i] = convert.wrong[convert.swapped];
        if (share.direct_wrong[i] * 100 > convert.checked) {
            convert.direct = 0;
        }
    }
    memcpy(convert.wrong, wrong, sizeof wrong);
    convert.checked = checked;
    if (convert.direct) {
        for (y = 0; y < SMALL_H; ++y) {
            for (x = 0; x < SMALL_W; ++x) {
                lay(x, y, tone(x / 16, y / 16, 0), tone(x / 16, y / 16, 1), tone(x / 16, y / 16, 2));
            }
        }
        CacheRangeFlush(share.m.at, share.m.size, WRITE_BACK);
        if (!convert_try(SMALL_W, SMALL_H)) {
            direct_stuck();
            return;
        }
        convert_compare_blocks((const u16 *)layer_state.m.at, &share.blocks_wrong, &share.edge_wrong);
        if (share.blocks_wrong * 100 > SMALL_W / 16 * (SMALL_H / 16) * 16) {
            convert.direct = 0;
        }
    }
    convert.w = convert.test = 0;
}

// After the test of the other chip: only with the smaller picture, which that one enlarges
static void share_start(void) {
    static const u32 REGIONS[] = {0, 2};
    memset(&share, 0, sizeof share);
    if (share_never || !convert.on || !convert.big) {
        share.error = share_never ? share_never : 1;
        return;
    }
    share.work.size = (h264_chip_need(SMALL_W, SMALL_H) + 31) & ~31u;
    if (!pool_take(&share.m, share.work.size + SHARE_BESIDE, REGIONS)) {
        share.error = 2;
        return;
    }
    share.dev = CreateFileW(L"MPE1:", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0x80, NULL);
    if (share.dev == INVALID_HANDLE_VALUE) {
        share.dev = NULL;
        share.error = 3;
        return;
    }
    share.go = CreateEventW(NULL, FALSE, FALSE, NULL);
    share.done = CreateEventW(NULL, FALSE, FALSE, NULL);
    share.thread = share.go && share.done ? CreateThread(NULL, 65536, share_thread, NULL, 0x10000, NULL) : NULL;
    if (!share.thread) {
        share.error = 4;
        return;
    }
    share_direct();
    if (convert.error) {
        share.error = 12;
        return;
    }
    share.work.at = share.m.at;
    share.work.physical = share.m.physical;
    share.work.draw = share_draw;
    share.work.wait = share_wait;
    share.on = 1;
    h264_chip(decoder, &share.work);
}

// From now on the picture is copied again. The settings may only change while the other chip rests
static void direct_end(void) {
    while (convert.direct && convert.busy) {
        if (WaitForSingleObject(convert.done, CONVERT_LATE)) {
            direct_stuck();
            return;
        }
    }
    if (convert.direct) {
        convert.direct = 0;
        convert.w = 0;
    }
}

// Between two pictures: is it still allowed, and still right?
static void share_look(void) {
    u32 to[8];
    if (!share.on || share.off) {
        return;
    }
    h264_chip_report(decoder, to);
    if (live.cameras) {
        share.error = share_never = 7;
    } else if (to[3]) {
        share.error = share_never = 10;
    }
    if (share.error) {
        share.off = 1;
        direct_end();
        h264_chip(decoder, NULL);
    }
}

// After the decoder has ended
static void share_end(void) {
    if (share.busy && share_never != 5 && WaitForSingleObject(share.done, SHARE_LATE) && share.busy) {
        share_never = 5;
    }
    share.stop = 1;
    if (share_never == 5) {
        return; // the chip may still write into its memory: that is lost until the unit starts again
    }
    if (share.thread) {
        SetEvent(share.go);
        if (WaitForSingleObject(share.thread, SHARE_LATE)) {
            share_never = 8;
            return;
        }
        CloseHandle(share.thread);
    }
    if (share.go) {
        CloseHandle(share.go);
    }
    if (share.done) {
        CloseHandle(share.done);
    }
    if (share.dev) {
        CloseHandle(share.dev);
    }
    pool_give(&share.m);
}

static void share_report(void) {
    static u32 to[8];
    if (decoder) {
        h264_chip_report(decoder, to);
    }
    rpt_s(share.on ? "SHARED: with the chip" : "SHARED: without the chip");
    rpt_s(", reason ");
    rpt_u(share.error);
    rpt_s("; pictures by the chip ");
    rpt_u(to[0]);
    rpt_s(", not possible ");
    rpt_u(to[1]);
    rpt_s("; blocks compared ");
    rpt_u(to[2]);
    rpt_s(", WRONG ");
    rpt_u(to[3]);
    rpt_s(", the first one ");
    rpt_u(to[4]);
    rpt_nl();
    rpt_s("the chip stopped ");
    rpt_u(share.stops);
    rpt_s(" times, ");
    rpt_u(share.stops_together);
    rpt_s(" of them while the other chip worked; blocks missing there ");
    rpt_u(to[6]);
    rpt_s(", the last time from ");
    rpt_u(to[7]);
    rpt_s("; both chips at once ");
    rpt_u(share.together);
    rpt_s(" times; longer than 20 ms ");
    rpt_u(share.over_20);
    rpt_s(", than 50 ms ");
    rpt_u(share.over_50);
    rpt_nl();
    rpt_s(convert.direct ? "the picture is read where it is, " : "the picture is copied, ");
    rpt_u(convert.direct);
    rpt_s("; wrong pixels in the test ");
    rpt_u(share.direct_wrong[0]);
    rpt_s(" and ");
    rpt_u(share.direct_wrong[1]);
    rpt_s(", blocks ");
    rpt_u(share.blocks_wrong);
    rpt_s(", at the edges ");
    rpt_u(share.edge_wrong);
    rpt_s("; read directly ");
    rpt_u(convert.direct_n);
    ms1(" pictures, each ", per(convert.direct_t, convert.direct_n));
    rpt_s(" ms, copied ");
    rpt_u(convert.copied_n);
    ms1(", each ", per(convert.copied_t, convert.copied_n));
    rpt_s(" ms");
    rpt_nl();
    ms1("the chip needs ", per(share.took, share.n));
    ms1(" ms for a picture, longest ", share.most);
    ms1("; the decoder waited for it ", per(share.t_wait, share.n));
    ms1(" ms, longest ", share.waited_most);
    rpt_s(", ");
    rpt_u(share.waits);
    rpt_s(" times; two pictures at once ");
    rpt_u(share.apart);
    rpt_s(" times; memory ");
    rpt_u(share.m.region);
    rpt_s(", ");
    rpt_u(share.m.size);
    rpt_nl();
}
