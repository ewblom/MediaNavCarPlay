// A layer of the display chip that holds the CarPlay picture, so that it need not be copied to the screen.
//
// Part of cplive.c, inside live.c. The chip puts up to four pictures on top of each other: 0 the desktop, 2 the
// navigation, 3 the reversing camera. Layer 1 is free. The requests and values are the ones the display driver of this
// unit takes (ddi_au13xxlcd.dll) and its camera program uses (RVC.DLL). The camera has priority
// 2. Ours gets 1, like the navigation, so the chip itself keeps the camera on top. A layer also lies over the windows
// of other programs, for example the volume. So it is only on while nothing covers our window, and otherwise the
// picture goes the old way, through the window. The window thread switches the layer. The decoder thread fills it, or
// the chip does (convert.c). Then there are two pictures in turn, and only a finished one is on the screen.
//
// Copyright (c) 2026 ewblom. Licence: GPL-3.0, see the file LICENSE. Sources of others: THIRD_PARTY_NOTICES.md.


#define LAYER       1u
#define LAYER_BYTES (WIDTH * HEIGHT * 2)
// priority 1, 16 bits a pixel (565), and the first pixel in the low half of a word, as the driver sets it for the
// desktop. Without that last bit every two neighbours change places
#define LAYER_LOOK    0x4C000000u
#define LAYER_ORDER   0x00400000u
#define LAYER_ON      0x229C44
#define LAYER_OFF     0x229C48
#define LAYER_CLEAR   0x229C50
#define LAYER_SET     0x229C74
#define LAYER_ADDRESS 0x229C78
#define POOL_TAKE     0x220404u
#define POOL_GIVE     0x220408u
#define WRITE_BACK    0x21u // first and second level of the cache

// what the memory driver takes and fills in
typedef struct {
    u32 token;
    u8 *at;
    u32 physical, size, flags, region, unused[2];
} Pool;

static struct {
    HANDLE dev;
    Pool m;
    // use: the decoder draws into it; filled: what it draws into holds a whole picture; on: the chip shows it
    volatile u32 use, filled, on;
    u32 t_fill, t_turn, shows, error;
} layer_state;

// Memory in one piece, from the first part of the pool that has it.
static int pool_take(Pool *m, u32 n, const u32 *regions) {
    DWORD got;
    u32 i;
    if (!layer_state.dev) {
        layer_state.dev = CreateFileW(L"MEM1:", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0x80, NULL);
    }
    for (i = 0; i < 2 && layer_state.dev != INVALID_HANDLE_VALUE; ++i) {
        memset(m, 0, sizeof *m);
        m->size = n;
        m->region = regions[i];
        if (DeviceIoControl(layer_state.dev, POOL_TAKE, m, sizeof *m, NULL, 0, &got, NULL) && m->token && m->physical) {
            return 1;
        }
    }
    memset(m, 0, sizeof *m);
    return 0;
}

static void pool_give(Pool *m) {
    DWORD got;
    if (m->at) {
        DeviceIoControl(layer_state.dev, POOL_GIVE, m, sizeof *m, NULL, 0, &got, NULL);
    }
    m->at = NULL;
}

static int layer_ask(i32 code, const void *in, i32 n) {
    HANDLE dc = GetDC(NULL);
    int r = ExtEscape(dc, code, n, in, 0, NULL);
    ReleaseDC(NULL, dc);
    return r;
}

static void layer_switch(u32 on) {
    u32 which = LAYER;
    layer_ask(on ? LAYER_ON : LAYER_OFF, &which, sizeof which);
    layer_state.on = on;
    layer_state.shows += on;
}

static void layer_flush(u32 from, u32 to) {
    CacheRangeFlush(layer_state.m.at + from * WIDTH * 2, (to - from) * WIDTH * 2, WRITE_BACK);
}

#include "convert.c"

// Before the iPhone is there. t_window: how long the old way takes for a whole picture. Without a gain the old way
// stays
static void layer_start(u32 t_window) {
    // 2: the part for the display, 0: the one for the video hardware. 1 belongs to the camera
    static const u32 REGIONS[] = {2, 0};
    u32 set[8] = {LAYER, 0, LAYER_LOOK | (WIDTH - 1) << 11 | (HEIGHT - 1), WIDTH * 2 << 8, 0, 0, 0, 0};
    u32 address[3] = {LAYER, 0, 0}, i, t;
    if (!pool_take(&layer_state.m, LAYER_BYTES * 2, REGIONS)) {
        layer_state.error = layer_state.dev == INVALID_HANDLE_VALUE ? 1 : 2;
        return;
    }
    // the best of three: another program that works for a moment must not decide this
    for (i = 0; i < 3; ++i) {
        t = ticks();
        memset(layer_state.m.at, 0, LAYER_BYTES);
        layer_flush(0, HEIGHT);
        t = ticks() - t;
        if (!i || t < layer_state.t_fill) {
            layer_state.t_fill = t;
        }
    }
    if (layer_state.t_fill > t_window) {
        layer_state.error = 3;
        return;
    }
    convert_start();
    // the chip that makes the colours may put the neighbours the other way round than the processor
    set[2] |= convert.on && convert.swapped ? 0 : LAYER_ORDER;
    memset(layer_state.m.at, 0, LAYER_BYTES * 2);
    CacheRangeFlush(layer_state.m.at, LAYER_BYTES * 2, WRITE_BACK);
    address[2] = layer_state.m.physical;
    if (layer_ask(LAYER_SET, set, sizeof set) <= 0) {
        layer_state.error = 4;
        return;
    }
    // the chip has two addresses and takes them in turn: both are ours
    for (i = 0; i < 2; ++i) {
        layer_ask(LAYER_ADDRESS, address, sizeof address);
        Sleep(40);
    }
}

static int layer_ready(void) {
    return layer_state.m.at && !layer_state.error;
}

// 1 = our window is seen everywhere. 25 places, closer together than the windows of the factory are large. The first
// row is inside the volume of MicomManager.exe: x 108 to 690, y 16 to 79
static int all_ours(void) {
    i32 x, y;
    for (y = 48; y < (i32)HEIGHT; y += 96) {
        for (x = 80; x < (i32)WIDTH; x += 160) {
            if (WindowFromPoint(x, y) != live.wnd) {
                return 0;
            }
        }
    }
    return 1;
}

// Called again and again by the window thread
static void layer_watch(void) {
    u32 use = layer_ready() && live.shown && !UNSEEN && all_ours(), on;
    if (live.cameras && convert.on) {
        // the camera uses the same chip
        convert.error = convert_never = 7;
        layer_state.error = 7;
    }
    if (use != layer_state.use) {
        layer_state.use = use;
        layer_state.filled = 0;
        layer_state.t_turn = GetTickCount();
        live.paint = 1;
        SetEvent(queue.ev);
    }
    // The camera and the menu get the screen at once. For a small window, like the volume, the layer stays on until our
    // window has the picture too: it still holds an old one
    on = use ? layer_state.filled : layer_state.on && !UNSEEN && !layer_state.filled && age(layer_state.t_turn) < 200;
    if (on != layer_state.on) {
        layer_switch(on);
    }
}

// After the other threads have ended. The decoder has no memory after this
static void layer_end(void) {
    u32 clear[8] = {LAYER, 0, 0, 0, 0, 0, 0, 0};
    int quiet = convert_end();
    if (layer_state.m.at) {
        layer_switch(0);
        layer_ask(LAYER_CLEAR, clear, sizeof clear);
    }
    // memory that the chip may still write to is lost until the unit starts again
    if (quiet) {
        pool_give(&layer_state.m);
        pool_give(&convert.m);
    }
    if (layer_state.dev && layer_state.dev != INVALID_HANDLE_VALUE) {
        CloseHandle(layer_state.dev);
    }
    memset(&layer_state, 0, sizeof layer_state);
}
