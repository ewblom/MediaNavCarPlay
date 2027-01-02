// CarPlay on the unit's own screen.
//
// Part of cplive.c. Three threads. The network thread decrypts the pictures into a queue and sends the touches. The
// decoder thread takes them out, decodes and draws. The window thread takes the touches and watches the reversing
// camera. Only the network thread writes to the report. The camera comes first. The factory shows it in a window named
// "RVC WND" that is always on top, our window is a normal one, so it lies below. And while that window is visible
// nothing is drawn here at all, and no touch reaches the iPhone. Beside the factory menu (AppMain): CarPlay comes to
// the front when the iPhone is plugged in, when somebody calls, and with the voice button. The car picture in CarPlay
// leads back to the menu, and there a "CarPlay" button on the home screen leads to CarPlay again. While the menu is in
// front the pictures are still decoded, but not drawn. When the menu comes to the front by itself, it stays there:
// somebody pressed one of its buttons. Only in the first seconds CarPlay goes back on top, because the factory may
// announce the new USB device. The delay stays small because the iPhone gets no room for more while HOLD pictures wait:
// then it leaves pictures out by itself.
//
// Copyright (c) 2026 ewblom. Licence: GPL-3.0, see the file LICENSE. Sources of others: THIRD_PARTY_NOTICES.md.

#include "h264.h"
#include "colour.h"
#define WM_MOUSEMOVE 0x0200
#define SLOTS        128u
#define HOLD         2u // the one that is being decoded, and the next
// later than this, and more than HOLD waiting: every second picture is not drawn, so that decoding catches up
#define LATE_MS     150u
#define CORNER      60 // size of the corner that ends the program
#define CORNER_MS   3000u
#define BLOCKS      (WIDTH / 16 * (HEIGHT / 16))
#define FRONT_MS    6000u // so long after CarPlay appeared the menu may not cover it
#define GREEN       RGB(52, 199, 89)
#define TAB_X       79 // the button on the home screen of the car, below the tiles
#define TAB_Y       410
#define TAB_W       643
#define TAB_H       62
#define SETTLE      4     // so many looks at the screen, 50 ms apart, have to agree
#define DOT_MS      400u  // the dots on the start screen
#define MAY_WAIT_MS 3000u // for a complete picture after an error

static struct {
    u32 off, len, came, phone;
    u8 kind, lost;
} slots[SLOTS];

static struct {
    CRITICAL_SECTION cs;
    HANDLE ev;
    volatile u32 n;
    u32 head, wr, room, most, full, lost, t_creep;
    i32 early;
    u8 early_on;
} queue;

static struct {
    // want: 1 = show CarPlay, 2 = show the menu of the car
    HWND wnd, tab; // tab: the button on the home screen of the car
    volatile u32 hidden, want;
    u32 t_front, shows, hides, covered, by_car, by_tab;
    volatile u32 stop, leave, sad, begun, camera, paint, want_key, shown, failed;
    u32 cameras, keys, t_key;
    HANDLE ui, dec;
    const WCHAR *volatile stage;
    u8 down, corner;
    u32 t_down, moves, dragged, t_moved, gap_most;
} live;

static struct {
    u32 frames, errors, skipped, late, decode, draw, decode_most, draw_most, blocks, wait, wait_most, lag, lag_most,
        lag_n, freq, broken, t_broken, t_show, t_first, size, undrawn, convert, calls, sent, call, t_all, t_small,
        layered, t_second, second, most_second;
    u32 cell, w, h; // a block of the picture covers so many pixels of the screen; its size in blocks
    u32 took[100];  // pictures that took so many ms to decode; the last one: that or more
} draw;

// what: 0 up, 1 down, 2 moved
static struct {
    u8 what;
    i16 x, y;
} touches[32];

static struct {
    u32 head, n, t_move, sent, dropped;
} touch_queue;

static struct {
    u32 left, pages, homes; // steps still to do; how often a page was turned, and how often the home button was pressed
    i32 x, y, step;
} slide;

static u32 age(u32 t);
// The buttons on the steering wheel. The factory's MicomManager gets them from the controller and posts each one to the
// window of the class "AppMain", the factory menu: message 0x8064, wParam command << 16 | 0x300, command 0x76 = a
// button, lParam = which one. Volume it handles by itself. A hidden window of that class takes the buttons. When the
// menu runs, ours lies in front of it, so that MicomManager finds ours first. It keeps the buttons that belong to
// CarPlay at that moment and passes on everything else, so the menu goes on as if nothing had changed. It has its own
// thread and lives as long as the program, also between two sessions: the factory programs look for the menu only once
// and then keep that window for ever (CmnDll.dll, IntGetProcessHandle). One that found ours would never reach the menu
// again after we closed it, until the car restarts.
#define MENU_CLASS L"AppMain"
#define BUTTONS    12

static struct {
    u32 seen[BUTTONS], other, sent, dropped;
    u8 q[8];
    u32 head, n;
} wheel;

// our window with the name of the menu
static struct {
    HWND wnd, menu;
    DWORD process;
    u32 first, passed, stuck;
} button_state;

// which windows lay in front of CarPlay
static struct {
    WCHAR cls[24], name[24];
    u32 n;
} covers[8];

static u32 cover_count;
static int installed; // started by the unit itself, see install.c
static const RECT DOTS = {371, 380, 429, 390};
static int sound_ours(void), sound_other(void);
static void sound_again(void), mic_send(void);
#define UNSEEN (live.camera || live.hidden)

// ---- the queue. Every picture stands in one piece in `video` --------------------------------------------------------
static u8 *take_room(u32 n) {
    u32 first, at = 0, ok = 0;
    n = (n + 7) & ~7u;
    EnterCriticalSection(&queue.cs);
    if (queue.n < SLOTS) {
        first = queue.n ? slots[queue.head].off : 0;
        if (!queue.n) {
            ok = n <= VIDEO_MAX;
        } else if (queue.wr > first) {
            if (n <= VIDEO_MAX - queue.wr) {
                at = queue.wr;
                ok = 1;
            } else {
                ok = n < first;
            }
        } else {
            at = queue.wr;
            ok = n < first - queue.wr;
        }
    }
    if (ok) {
        queue.room = at;
        if (!queue.n) {
            queue.wr = at;
        }
    } else {
        ++queue.full;
        queue.lost = 1;
    }
    LeaveCriticalSection(&queue.cs);
    return ok ? video_memory + at : NULL;
}

static void take_done(u8 *p, u32 n) {
    u32 i, now = GetTickCount(), phone = le(video.hdr + 12, 4) * 1000u + ((le(video.hdr + 8, 4) >> 16) * 1000u >> 16);
    i32 d = (i32)(now - phone);
    // the two clocks may drift apart a little
    if (now - queue.t_creep > 5000) {
        queue.t_creep = now;
        ++queue.early;
    }
    // the quickest one: what the others need longer is the delay
    if (video.hdr[4] == 0 && (!queue.early_on || d - queue.early < 0)) {
        queue.early = d;
        queue.early_on = 1;
    }
    EnterCriticalSection(&queue.cs);
    i = (queue.head + queue.n) % SLOTS;
    slots[i].off = queue.room;
    slots[i].len = n;
    slots[i].came = now;
    slots[i].phone = phone;
    slots[i].kind = video.hdr[4];
    slots[i].lost = (u8)queue.lost;
    queue.lost = 0;
    queue.wr = queue.room + ((n + 7) & ~7u);
    ++queue.n;
    if (queue.n > queue.most) {
        queue.most = queue.n;
    }
    LeaveCriticalSection(&queue.cs);
    SetEvent(queue.ev);
}

static int air_full(u32 app) {
    return app == K_SCREEN && queue.n >= HOLD;
}

// ---- decoding and drawing -------------------------------------------------------------------------------------------
static HANDLE screen_dc, memory_dc;
static void *screen_pixels;
static Decoder *decoder;
static u32 shown_ids[BLOCKS];
static u32 us(u32 t);
static void ms1(const char *s, u32 v);

// How long the processor worked for a thread. What is missing up to the real time went to the other threads and
// programs. own: with our own code, or only what the system and its drivers did for the thread
static u32 system_ms(HANDLE t, int own) {
    ULARGE a, b, k, u;
    if (!GetThreadTimes(t, &a, &b, &k, &u)) {
        return 0;
    }
    return ((k.lo >> 4 | k.hi << 28) + (own ? u.lo >> 4 | u.hi << 28 : 0)) / 625;
}

static u32 thread_ms(HANDLE t) {
    return system_ms(t, 1);
}

static u32 ticks(void) {
    LARGE c;
    QueryPerformanceCounter(&c);
    return c.lo >> 4 | c.hi << 28;
}

// Putting pixels on the screen costs far more than making them, and every call costs something on its own. So only what
// changed is sent, and two areas become one when the blocks between them are cheaper than another call. draw.call is
// measured at the start: one call is worth so many blocks.
typedef struct {
    u32 x0, y0, x1, y1;
} Area;

static void to_screen(const Area *a) {
    i32 c = (i32)draw.cell;
    BitBlt(screen_dc, (i32)a->x0 * c, (i32)a->y0 * c, (i32)(a->x1 - a->x0) * c, (i32)(a->y1 - a->y0) * c, memory_dc,
           (i32)a->x0 * c, (i32)a->y0 * c, SRCCOPY);
    ++draw.calls;
    draw.sent += (a->x1 - a->x0) * (a->y1 - a->y0);
}

static u32 size_of(const Area *a) {
    return (a->x1 - a->x0) * (a->y1 - a->y0);
}

static void wide(const WCHAR *s, u32 most) {
    for (; most && *s; --most, ++s) {
        rpt_c((char)(*s < 127 ? *s : '?'));
    }
}

#include "layer.c"
#include "share.c"
#include "busy.c"
#include "pages.c"

// One block on a screen that is larger than the picture: each pixel takes the nearest one. Only while the chip cannot
// do it, for example while the volume of the car lies over the picture.
static void block_enlarged(const Picture *p, u32 x, u32 y, u16 *to, u32 cell) {
    static u16 tile[256];
    u32 i, k;
    Picture q = *p;
    const u16 *from;
    q.y += y * 16 * (u32)p->stride + x * 16;
    q.u += y * 8 * (u32)p->cstride + x * 8;
    q.v += y * 8 * (u32)p->cstride + x * 8;
    colour_block(&q, 0, 0, tile, 32);
    to += y * cell * WIDTH + x * cell;
    for (k = 0; k < cell; ++k, to += WIDTH) {
        from = tile + (2 * k + 1) * 8 / cell * 16;
        for (i = 0; i < cell; ++i) {
            to[i] = from[(2 * i + 1) * 8 / cell];
        }
    }
}

// full: everything, otherwise only the blocks that changed since the last time. Into the layer of the display chip, or
// else through our window
static void blit(int full) {
    enum {
        AREAS = 12
    };

    const Picture *p = decoder ? h264_picture(decoder) : NULL;
    static u32 was_layer;
    u32 x, y, w, h, i, k, n = 0, t = ticks(), t0 = t, layer = layer_state.use, top = HEIGHT, end = 0, fits;
    void *to = layer ? (void *)layer_state.m.at : screen_pixels;
    Area a[AREAS], r, u;
    if (!p || p->w > (int)WIDTH || p->h > (int)HEIGHT) {
        return;
    }
    live.begun = 1; // from here on the start screen may not be painted over the picture
    w = (u32)p->w / 16;
    h = (u32)p->h / 16;
    // whole pixels for each block, and the same shape as the screen. Another picture is shown as it is, at the top left
    draw.cell = WIDTH / w;
    fits = w * draw.cell == WIDTH && h * draw.cell == HEIGHT;
    if (!fits) {
        draw.cell = 16;
    }
    full |= w != draw.w || h != draw.h;
    draw.w = w;
    draw.h = h;
    if (layer && convert.on) {
        if (!fits || (draw.cell != 16 && !convert.big)) {
            convert.error = layer_state.error = 6;
            return;
        }
        was_layer = 1;
        if (convert.direct && !h264_laid(decoder)) {
            direct_end();
        }
        convert_picture(convert.direct ? h264_laid(decoder) : p);
        ++draw.layered;
        draw.draw += us(ticks() - t0);
        return;
    }
    p = h264_planar(decoder);   // the processor makes the colours
    full |= layer != was_layer; // the other one holds an older picture
    was_layer = layer;
    for (y = 0; y < h; ++y) {
        for (x = 0; x < w;) {
            // one run of changed blocks, small holes included
            for (r.x0 = r.x1 = x, k = 0; x < w && k <= draw.call; ++x) {
                if (!full && p->ids[y * w + x] == shown_ids[y * w + x]) {
                    if (r.x1 > r.x0) {
                        ++k;
                    } else {
                        r.x0 = r.x1 = x + 1;
                    }
                    continue;
                }
                shown_ids[y * w + x] = p->ids[y * w + x];
                if (draw.cell == 16) {
                    colour_block(p, (int)x, (int)y, to, WIDTH * 2);
                } else {
                    block_enlarged(p, x, y, to, draw.cell);
                }
                ++draw.blocks;
                r.x1 = x + 1;
                k = 0;
            }
            if (r.x1 == r.x0) {
                continue;
            }
            r.y0 = y;
            r.y1 = y + 1;
            if (layer) {
                top = top < y ? top : y;
                end = y + 1;
                continue;
            }
            for (i = 0; i < n; ++i) {
                u.x0 = a[i].x0 < r.x0 ? a[i].x0 : r.x0;
                u.x1 = a[i].x1 > r.x1 ? a[i].x1 : r.x1;
                u.y0 = a[i].y0;
                u.y1 = r.y1;
                if (size_of(&u) <= size_of(&a[i]) + size_of(&r) + draw.call) {
                    a[i] = u;
                    break;
                }
            }
            if (i < n) {
                continue;
            }
            // the oldest one is finished most probably
            if (n == AREAS) {
                draw.convert += us(ticks() - t);
                to_screen(&a[0]);
                t = ticks();
                memmove(a, a + 1, (AREAS - 1) * sizeof *a);
                --n;
            }
            a[n++] = r;
        }
    }
    draw.convert += us(ticks() - t);
    for (i = 0; i < n; ++i) {
        to_screen(&a[i]);
    }
    if (layer) {
        if (end) {
            layer_flush(top * draw.cell, end * draw.cell);
        }
        ++draw.layered;
    }
    if (layer == layer_state.use) {
        layer_state.filled = 1;
    }
    t = us(ticks() - t0);
    draw.draw += t;
    if (t > draw.draw_most) {
        draw.draw_most = t;
    }
}

// Measured once, before the iPhone is there: the whole screen in one call, and 60 single blocks. The screen is black at
// that moment anyway.
static void screen_speed(void) {
    Area a = {0, 0, WIDTH / 16, HEIGHT / 16};
    u32 i, t, one;
    draw.cell = 16;
    t = ticks();
    to_screen(&a);
    draw.t_all = ticks() - t;
    t = ticks();
    for (i = 0; i < 60; ++i) {
        a.x0 = i % 50;
        a.x1 = a.x0 + 1;
        a.y0 = i / 50;
        a.y1 = a.y0 + 1;
        to_screen(&a);
    }
    draw.t_small = ticks() - t;
    one = draw.t_all / BLOCKS;
    draw.call = one ? draw.t_small / 60 / one : 8;
    draw.call = draw.call < 2 ? 2 : draw.call > 60 ? 60 : draw.call;
    draw.calls = draw.sent = 0;
}

static void nal(const u8 *p, u32 n, int *done) {
    u32 before = h264_count(decoder);
    int r = n ? h264_nal(decoder, p, (int)n) : 0;
    if (r < 0) {
        ++draw.errors;
        if (!draw.broken) {
            draw.broken = 1;
            draw.t_broken = GetTickCount();
        }
        live.want_key = 1;
    }
    // the one before this may have become ready while this one was read
    if (h264_count(decoder) != before) {
        *done = r == 2 ? 2 : 1;
    }
}

// The picture that the chip works on: when it came, and its time on the iPhone. spent: on it so far
static struct {
    u32 came, phone, spent;
} on_its_way;

// A picture is there: onto the screen with it. t: how long it took
static void ready(u32 came, u32 phone, u32 t) {
    u32 k, i, now, late;
    t += on_its_way.spent;
    on_its_way.spent = 0;
    pages_look(h264_picture(decoder));
    draw.decode += t;
    if (t > draw.decode_most) {
        draw.decode_most = t;
    }
    ++draw.took[t / 1000 < 99 ? t / 1000 : 99];
    ++draw.frames;
    now = GetTickCount();
    late = now - phone - (u32)queue.early;
    if ((i32)late < 0) {
        late = 0;
    }
    k = draw.undrawn;
    draw.undrawn = 1;
    if (UNSEEN) {
        live.paint = 1;
        return;
    }
    // never two in a row: even steps look smoother than jumps
    if (live.shown && !k && late > LATE_MS && queue.n > HOLD) {
        ++draw.late;
        return;
    }
    t = ticks();
    i = live.paint || !live.shown;
    live.paint = 0;
    blit((int)i);
    draw.undrawn = 0;
    now = GetTickCount();
    draw.t_show = now;
    if (age(draw.t_second) >= 1000) {
        draw.t_second = now;
        draw.second = 0;
    }
    if (++draw.second > draw.most_second) {
        draw.most_second = draw.second;
    }
    if (!live.shown++) {
        draw.t_first = now;
    }
    k = now - came;
    draw.wait += k;
    if (k > draw.wait_most) {
        draw.wait_most = k;
    }
    late = now - phone - (u32)queue.early;
    draw.lag += late;
    if (late > draw.lag_most) {
        draw.lag_most = late;
    }
}

static void decode(const u8 *p, u32 n, u32 kind, u32 came, u32 phone, u32 lost) {
    u32 at, k, i, a, t;
    int done = 0;
    const u8 *q;
    // avcC: the size of the length fields, then the settings of the stream
    if (kind == 1) {
        if (n < 7 || p[0] != 1) {
            ++draw.errors;
            return;
        }
        draw.size = (p[4] & 3u) + 1;
        at = 6;
        for (i = 0; i < 2; ++i) {
            u32 m = i ? (at < n ? p[at++] : 0) : p[5] & 31u;
            for (; m && at + 2 <= n; --m) {
                k = (u32)p[at] << 8 | p[at + 1];
                at += 2;
                if (k > n - at) {
                    ++draw.errors;
                    return;
                }
                nal(p + at, k, &done);
                at += k;
            }
        }
        return;
    }
    if (lost && !draw.broken) {
        draw.broken = 1;
        draw.t_broken = GetTickCount();
        live.want_key = 1;
    }
    if (!draw.size) {
        draw.size = 4;
    }
    // does it hold a picture that stands on its own?
    for (at = 0, i = 0; at + draw.size <= n; at += k) {
        for (k = 0, a = 0; a < draw.size; ++a) {
            k = k << 8 | p[at + a];
        }
        at += draw.size;
        if (!k || k > n - at) {
            ++draw.errors;
            live.want_key = 1;
            if (!draw.broken) {
                draw.broken = 1;
                draw.t_broken = GetTickCount();
            }
            return;
        }
        if ((p[at] & 31) == 5) {
            i = 1;
        }
    }
    // better a picture with faults than none
    if (i || (draw.broken && age(draw.t_broken) > MAY_WAIT_MS)) {
        draw.broken = 0;
        live.want_key = 0;
    }
    if (draw.broken) {
        ++draw.skipped;
        live.want_key = 1;
        return;
    }
    t = ticks();
    for (at = 0; at < n; at += k) {
        for (k = 0, a = 0; a < draw.size; ++a) {
            k = k << 8 | p[at + a];
        }
        at += draw.size;
        q = p + at;
        nal(q, k, &done);
    }
    t = us(ticks() - t);
    if (done == 2) {
        // that was the picture before this one
        u32 c = on_its_way.came, o = on_its_way.phone;
        on_its_way.came = came;
        on_its_way.phone = phone;
        ++share.apart;
        ready(c, o, t);
        return;
    }
    if (!done) {
        on_its_way.came = came;
        on_its_way.phone = phone;
        on_its_way.spent += t;
        return;
    }
    ready(came, phone, t);
}

static DWORD live_decode(void *x) {
    u32 i;
    while (!live.stop) {
        share_look();
        if (!queue.n && h264_waiting(decoder)) {
            // nothing else to do: wait for the chip
            i = ticks();
            h264_finish(decoder);
            ready(on_its_way.came, on_its_way.phone, us(ticks() - i));
            continue;
        }
        // the last picture always gets to the screen
        if (!queue.n) {
            WaitForSingleObject(queue.ev, 100);
            if (!queue.n && draw.frames && !UNSEEN && (live.paint || draw.undrawn)) {
                i = live.paint || !live.shown;
                live.paint = draw.undrawn = 0;
                blit((int)i);
                if (!live.shown) {
                    live.shown = 1;
                    draw.t_first = draw.t_show = GetTickCount();
                }
            }
            continue;
        }
        i = queue.head;
        decode(video_memory + slots[i].off, slots[i].len, slots[i].kind, slots[i].came, slots[i].phone, slots[i].lost);
        EnterCriticalSection(&queue.cs);
        queue.head = (queue.head + 1) % SLOTS;
        --queue.n;
        LeaveCriticalSection(&queue.cs);
    }
    return 0;
}

// ---- the window -----------------------------------------------------------------------------------------------------
static void touch_add(u32 what, i32 x, i32 y) {
    u32 i;
    x = x < 0 ? 0 : x >= (i32)WIDTH ? (i32)WIDTH - 1 : x;
    y = y < 0 ? 0 : y >= (i32)HEIGHT ? (i32)HEIGHT - 1 : y;
    EnterCriticalSection(&queue.cs);
    i = (touch_queue.head + touch_queue.n - 1) % 32;
    // only the newest place counts
    if (what == 2 && touch_queue.n && touches[i].what == 2) {
        touches[i].x = (i16)x;
        touches[i].y = (i16)y;
    } else if (touch_queue.n < 31 || (what == 0 && touch_queue.n < 32)) {
        i = (touch_queue.head + touch_queue.n++) % 32;
        touches[i].what = (u8)what;
        touches[i].x = (i16)x;
        touches[i].y = (i16)y;
    } else {
        ++touch_queue.dropped;
    }
    LeaveCriticalSection(&queue.cs);
}

static int in_corner(i32 x, i32 y) {
    return x >= (i32)WIDTH - CORNER && y < CORNER;
}

static void dib_info(BITMAPINFO565 *b) {
    memset(b, 0, sizeof *b);
    b->biSize = 40;
    b->biWidth = WIDTH;
    b->biHeight = -(i32)HEIGHT;
    b->biPlanes = 1;
    b->biBitCount = 16;
    b->biCompression = BI_BITFIELDS;
    b->mask[0] = 0xF800;
    b->mask[1] = 0x07E0;
    b->mask[2] = 0x001F;
}

// A square picture of ours, with its colours as 16 bit pixels.
static void picture(HANDLE d, i32 x, i32 y, i32 size, const u16 *pixels) {
    BITMAPINFO565 bi;
    HANDLE m, b, old;
    void *p = NULL;
    dib_info(&bi);
    bi.biWidth = size;
    bi.biHeight = -size;
    m = CreateCompatibleDC(d);
    b = CreateDIBSection(m, &bi, 0, &p, NULL, 0);
    if (b && p) {
        memcpy(p, pixels, (u32)(size * size * 2));
        old = SelectObject(m, b);
        BitBlt(d, x, y, size, size, m, 0, 0, SRCCOPY);
        SelectObject(m, old);
    }
    if (b) {
        DeleteObject(b);
    }
    DeleteDC(m);
}

static void paint(HANDLE d, const RECT *r, u32 colour) {
    HANDLE b = CreateSolidBrush(colour);
    FillRect(d, r, b);
    DeleteObject(b);
}

// n: how many characters, -1 = all
static void text(HANDLE d, const WCHAR *s, i32 n, RECT *r, i32 size, u32 colour) {
    LOGFONTW l;
    HANDLE f, old;
    memset(&l, 0, sizeof l);
    l.lfWeight = 600;
    l.lfCharSet = 1;
    l.lfHeight = -size;
    f = CreateFontIndirectW(&l);
    old = SelectObject(d, f);
    SetBkMode(d, TRANSPARENT);
    SetTextColor(d, colour);
    DrawTextW(d, s, n, r, DT_CENTER | DT_WORDBREAK);
    SelectObject(d, old);
    DeleteObject(f);
}

// The first line large, the rest small below it.
static void stage_text(HANDLE d, const WCHAR *s, i32 y, i32 y2, i32 w) {
    RECT a = {20, y, w - 20, y2}, b = {30, y2, w - 30, y2 + 60};
    i32 n = 0;
    while (s[n] && s[n] != '\n') {
        ++n;
    }
    text(d, s, n, &a, 30, RGB(255, 255, 255));
    if (s[n]) {
        text(d, s + n + 1, -1, &b, 20, RGB(170, 176, 188));
    }
}

// What is on the screen until CarPlay sends its first picture.
static void words(HANDLE d) {
    RECT all = {0, 0, WIDTH, HEIGHT}, r;
    u32 i, now = GetTickCount() / DOT_MS % 3;
    paint(d, &all, RGB(0, 0, 0));
    picture(d, (WIDTH - LOGO) / 2, 110, LOGO, LOGO_PIXELS);
    stage_text(d, live.stage, 240, 288, WIDTH);
    for (i = 0; !live.sad && i < 3; ++i) {
        r.left = (i32)(DOTS.left + 24 * i);
        r.top = DOTS.top;
        r.right = r.left + 10;
        r.bottom = DOTS.bottom;
        paint(d, &r, i == now ? GREEN : RGB(44, 50, 60));
    }
}

// 0 phone, 3 source, 5 mode, 6 next, 7 previous, 10 and 11 voice (short, long). The others (sound settings) always
// belong to the car. The source button changes to and fro: from CarPlay to the radio is the work of the car, and back
// to CarPlay is ours.

// not a button: the car plays something else now, so the music of the iPhone waits
#define PAUSE 50u
static void button_add(u32 code);

static int button_ours(u32 code) {
    if (code < BUTTONS) {
        ++wheel.seen[code];
    } else {
        ++wheel.other;
    }
    if (live.stop || live.camera || !event_channel.c.on) {
        return 0;
    }
    if (code == 3) {
        if (sound_ours()) {
            button_add(PAUSE);
        }
        return sound_other();
    }
    if (code == 5) {
        return !live.hidden;
    }
    return code == 0 || code == 10 || code == 11 || ((code == 6 || code == 7) && (!live.hidden || sound_ours()));
}

static void button_add(u32 code) {
    EnterCriticalSection(&queue.cs);
    if (wheel.n < 8) {
        wheel.q[(wheel.head + wheel.n++) % 8] = (u8)code;
    } else {
        ++wheel.dropped;
    }
    LeaveCriticalSection(&queue.cs);
}

static i32 button_proc(HWND h, u32 m, u32 wp, i32 lp) {
    DWORD r = 0;
    if (m == 0x8064 && wp >> 16 == 0x76 && button_ours((u32)lp)) {
        button_add((u32)lp);
        if (lp >= 10 || lp == 3 || (lp == 0 && !call_there)) {
            live_show(1);
        }
        return 0;
    }
    // 0x4A: WM_COPYDATA, longer messages between the factory programs
    if (button_state.menu && (m >= 0x400 || m == 0x4A)) {
        ++button_state.passed;
        if (m != 0x4A && !InSendMessage()) {
            return PostMessageW(button_state.menu, m, wp, lp);
        }
        if (!SendMessageTimeout(button_state.menu, m, wp, lp, 0, 3000, &r)) {
            ++button_state.stuck;
        }
        return (i32)r;
    }
    // a factory program wants the menu in front and found ours
    if (button_state.menu && m == 6 && (wp & 0xFFFF)) {
        SetForegroundWindow(button_state.menu);
        return 0;
    }
    return m == 0x8064 ? 0 : DefWindowProcW(h, m, wp, lp);
}

static void button_window(void) {
    WNDCLASSW wc;
    if ((button_state.menu = FindWindowW(MENU_CLASS, NULL))) {
        GetWindowThreadProcessId(button_state.menu, &button_state.process);
    }
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = button_proc;
    wc.lpszClassName = MENU_CLASS;
    RegisterClassW(&wc);
    // never visible
    button_state.wnd = CreateWindowExW(button_state.menu ? WS_EX_TOPMOST | WS_EX_NOACTIVATE : 0, MENU_CLASS,
                                       L"cplive buttons", WS_POPUP, 0, 0, 1, 1, NULL, NULL, NULL, NULL);
    button_state.first = FindWindowW(MENU_CLASS, NULL) == button_state.wnd;
}

static DWORD button_thread(void *x) {
    MSG m;
    CeSetThreadPriority(CE_CURTHREAD, 250);
    button_window();
    while (GetMessageW(&m, NULL, 0, 0) != -1) {
        DispatchMessageW(&m); // nobody ever sends WM_QUIT
    }
    return 0;
}

// ---- CarPlay or the menu of the car ---------------------------------------------------------------------------------
static void live_show(int on) {
    live.want = on ? 1 : 2;
}

// the iPhone may also send that while it starts
static void live_car(void) {
    if (live.shown && age(draw.t_first) > 2000) {
        ++live.by_car;
        live_show(0);
    }
}

// Looks like the tiles of the menu: grey light at the top, a glow of its own colour at the bottom. make_icon.py has the
// same numbers for the picture on it.
static void tab_paint(HANDLE d) {
    static const RECT EDGES[] = {
        {0, 0, TAB_W, 1}, {0, TAB_H - 1, TAB_W, TAB_H}, {0, 0, 1, TAB_H}, {TAB_W - 1, 0, TAB_W, TAB_H}};
    RECT r = {0, 0, TAB_W, 0}, t = {276, 13, 416, TAB_H};
    i32 i, light, glow;
    for (i = 0; i < TAB_H; ++i) {
        light = i < 31 ? 70 * (31 - i) / 31 : 0;
        glow = i > 43 ? (i - 43) * (i - 43) : 0;
        r.top = i;
        r.bottom = i + 1;
        paint(d, &r, RGB(light + 52 * glow / 340, light + 199 * glow / 340, light + 89 * glow / 340));
    }
    for (i = 0; i < 4; ++i) {
        paint(d, &EDGES[i], GREEN);
    }
    picture(d, 221, 6, ICON, ICON_PIXELS);
    text(d, L"CarPlay", -1, &t, 30, RGB(255, 255, 255));
}

static i32 tab_proc(HWND h, u32 m, u32 wp, i32 lp) {
    PAINTSTRUCT ps;
    HANDLE d;
    if (m == WM_ERASEBKGND) {
        return 1;
    }
    if (m == WM_LBUTTONUP) {
        ++live.by_tab;
        live_show(1);
        return 0;
    }
    if (m != WM_PAINT) {
        return DefWindowProcW(h, m, wp, lp);
    }
    d = BeginPaint(h, &ps);
    tab_paint(d);
    EndPaint(h, &ps);
    return 0;
}

static void to_front(void) {
    ShowWindow(live.wnd, SW_SHOW);
    SetForegroundWindow(live.wnd);
    live.paint = 1;
    SetEvent(queue.ev);
}

static void finger_up(void) {
    if (live.down) {
        live.down = 0;
        ReleaseCapture();
        touch_add(0, 0, 0);
    }
}

static void go_hide(void) {
    live.hidden = 1;
    ++live.hides;
    finger_up();
    ShowWindow(live.wnd, SW_HIDE);
}

// Is the home screen of the car in front? Its tiles have borders in fixed colours. One may differ, while it is pressed.
static u32 on_home(void) {
    static const struct {
        i32 x, y;
        u8 rgb[3];
    } TILES[] = {{79, 150, {0, 242, 246}},
                 {298, 150, {246, 48, 246}},
                 {517, 150, {16, 161, 255}},
                 {79, 300, {205, 255, 16}},
                 {517, 300, {246, 174, 0}}};

    HANDLE d = GetDC(NULL);
    u32 i, k, c, good = 0;
    for (i = 0; i < 5; ++i) {
        c = GetPixel(d, TILES[i].x, TILES[i].y);
        for (k = 0; k < 3; ++k) {
            i32 off = (i32)(c >> 8 * k & 255) - TILES[i].rgb[k];
            if (off < -24 || off > 24) {
                break;
            }
        }
        good += k == 3;
    }
    ReleaseDC(NULL, d);
    return good >= 4;
}

// Shows the button on the home screen, and takes it away on every other one
static void tab_show(void) {
    static u32 shown, same; // same: how often the home screen was seen without a break
    same = live.hidden && !live.camera && on_home() ? same + 1 : 0;
    if (!live.tab) {
        shown = 0;
    }
    if (shown == (same > SETTLE)) {
        return;
    }
    if (!live.tab) {
        live.tab = CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOACTIVATE, L"LiveTab", L"cplive button", WS_POPUP, TAB_X,
                                   TAB_Y, TAB_W, TAB_H, NULL, NULL, NULL, NULL);
    }
    if (live.tab) {
        shown = !shown;
        ShowWindow(live.tab, shown ? 4 : SW_HIDE); // 4: visible, without taking the focus
    }
}

// On the window thread, 20 times a second
static void view(void) {
    u32 want = live.want, i;
    HWND h;
    DWORD p = 0;
    WCHAR c[24], n[24];
    if (want) {
        live.want = 0;
    }
    if (want == 2 && !live.hidden) {
        go_hide();
    }
    if (want == 1) {
        live.t_front = GetTickCount();
        if (live.hidden) {
            live.hidden = 0;
            ++live.shows;
            to_front();
            sound_again();
        }
    }
    if (!UNSEEN && button_state.menu && (h = WindowFromPoint(400, 300)) && h != live.wnd) {
        GetWindowThreadProcessId(h, &p);
        memset(c, 0, sizeof c);
        memset(n, 0, sizeof n);
        GetClassNameW(h, c, 24);
        GetWindowTextW(h, n, 24);
        for (i = 0; i < cover_count && (memcmp(covers[i].cls, c, sizeof c) || memcmp(covers[i].name, n, sizeof n));
             i++) {
        }
        if (i < 8) {
            if (i == cover_count) {
                ++cover_count;
                memcpy(covers[i].cls, c, sizeof c);
                memcpy(covers[i].name, n, sizeof n);
            }
            ++covers[i].n;
        }
        // windows of other programs, like the volume, lie there on purpose
        if (p == button_state.process) {
            ++live.covered;
            if (age(live.t_front) < FRONT_MS) {
                to_front();
            } else {
                go_hide();
            }
        }
    }
    tab_show();
}

static i32 live_proc(HWND h, u32 m, u32 wp, i32 lp) {
    i32 x = (i16)(lp & 0xFFFF), y = (i16)((u32)lp >> 16);
    PAINTSTRUCT ps;
    HANDLE d;
    switch (m) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        d = BeginPaint(h, &ps);
        if (live.begun) {
            live.paint = 1;
            SetEvent(queue.ev);
        } else {
            words(d);
        }
        EndPaint(h, &ps);
        return 0;
    case WM_CLOSE:
        live.leave = 1;
        return 0;
    case WM_LBUTTONDOWN:
        if (live.camera) {
            return 0;
        }
        SetCapture(h);
        live.down = 1;
        live.corner = (u8)in_corner(x, y);
        live.t_down = live.t_moved = GetTickCount();
        touch_add(1, x, y);
        return 0;
    case WM_MOUSEMOVE:
        if (live.down && (wp & 1)) {
            u32 g = age(live.t_moved);
            if (!in_corner(x, y)) {
                live.corner = 0;
            }
            live.t_moved = GetTickCount();
            ++live.moves;
            if (g < 200) {
                live.dragged += g;
                if (g > live.gap_most) {
                    live.gap_most = g;
                }
            }
            touch_add(2, x, y);
        }
        return 0;
    case WM_LBUTTONUP:
        if (live.down) {
            live.down = 0;
            ReleaseCapture();
            touch_add(0, x, y);
        }
        return 0;
    default:
        break;
    }
    return DefWindowProcW(h, m, wp, lp);
}

static int camera_on(void) {
    HWND h = FindWindowW(NULL, L"RVC WND");
    return h && IsWindowVisible(h);
}

static DWORD live_window(void *x) {
    WNDCLASSW wc;
    MSG m;
    u32 t = 0, t_dot = 0;
    const WCHAR *stage = NULL;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = live_proc;
    wc.lpszClassName = L"LiveWindow";
    RegisterClassW(&wc);
    // A normal window on purpose, never WS_EX_TOPMOST: see the top of this file
    live.wnd = CreateWindowExW(0, wc.lpszClassName, L"cplive", WS_POPUP | WS_VISIBLE, 0, 0, WIDTH, HEIGHT, NULL, NULL,
                               NULL, NULL);
    if (!live.wnd) {
        live.failed = 1;
        return 0;
    }
    wc.lpfnWndProc = tab_proc;
    wc.lpszClassName = L"LiveTab";
    RegisterClassW(&wc);
    live.t_front = GetTickCount();
    if (!camera_on()) {
        SetForegroundWindow(live.wnd);
    }
    while (!live.stop) {
        if (age(t) >= 50) {
            u32 on = (u32)camera_on();
            t = GetTickCount();
            if (on && !live.camera) {
                ++live.cameras;
                live.camera = 1;
                finger_up();
            } else if (!on && live.camera) {
                live.camera = 0;
                live.paint = 1;
                SetEvent(queue.ev);
            }
            if (live.down && live.corner && age(live.t_down) >= CORNER_MS && !installed) {
                live.leave = 1;
            }
            view();
            layer_watch();
            aside(live.shown && !UNSEEN);
            if (stage != live.stage && !live.begun) {
                stage = live.stage;
                InvalidateRect(live.wnd, NULL, FALSE);
            }
            if (!live.begun && !live.sad && age(t_dot) >= DOT_MS) {
                t_dot = t;
                InvalidateRect(live.wnd, &DOTS, FALSE);
            }
        }
        // after the camera: touches that waited meanwhile do not reach the iPhone
        while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
        MsgWaitForMultipleObjectsEx(0, NULL, 25, 0xFF, 0); // a touch goes on at once
    }
    aside(0);
    if (live.down) {
        live.down = 0;
        ReleaseCapture();
    }
    if (layer_state.on) {
        layer_switch(0);
    }
    if (live.tab) {
        DestroyWindow(live.tab);
    }
    DestroyWindow(live.wnd);
    return 0;
}

static void live_stage(const WCHAR *s) {
    live.stage = s;
}

static HANDLE bitmap;

// What the iPhone is asked for. 30 whole pictures a second felt worse than 20 in every car test: the unit cannot always
// keep up, and the picture falls behind.
static u32 live_fps(void) {
    return 20;
}

// A smaller picture is ready sooner, but only the chip can enlarge it fast enough. So after the test of the chip.
static void choose(void) {
    picture_w = convert.big ? SMALL_W : WIDTH;
    picture_h = convert.big ? SMALL_H : HEIGHT;
}

static int live_start(void) {
    static u8 *mem;
    BITMAPINFO565 bi;
    LARGE f;
    u32 i;
    memset(&live, 0, sizeof live);
    memset(&draw, 0, sizeof draw);
    memset(&queue, 0, sizeof queue);
    memset(&wheel, 0, sizeof wheel);
    memset(&slide, 0, sizeof slide);
    memset(&pages, 0, sizeof pages);
    memset(&aside_state, 0, sizeof aside_state);
    live.stage = L"Connecting";
    InitializeCriticalSection(&queue.cs);
    queue.ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    memset(&layer_state, 0, sizeof layer_state);
    if (!mem) {
        mem = VirtualAlloc(NULL, h264_need((int)WIDTH, (int)HEIGHT) + 64, MEM_COMMIT, PAGE_READWRITE);
    }
    if (!mem || !queue.ev) {
        rpt_s("not enough memory for the picture");
        rpt_nl();
        return 0;
    }
    colour_start();
    QueryPerformanceFrequency(&f);
    draw.freq = f.lo >> 4 | f.hi << 28;
    live.ui = CreateThread(NULL, 65536, live_window, NULL, 0x10000, NULL);
    for (i = 0; live.ui && i < 100 && !live.wnd && !live.failed; ++i) {
        Sleep(20);
    }
    if (!live.wnd) {
        rpt_s("no window");
        rpt_nl();
        return 0;
    }
    CeSetThreadPriority(live.ui, 250);
    screen_dc = GetDC(live.wnd);
    memory_dc = CreateCompatibleDC(screen_dc);
    dib_info(&bi);
    memset(shown_ids, 0, sizeof shown_ids);
    bitmap = CreateDIBSection(memory_dc, &bi, 0, &screen_pixels, NULL, 0);
    if (!bitmap || !screen_pixels) {
        rpt_s("no memory for the screen, error ");
        rpt_u(GetLastError());
        rpt_nl();
        return 0;
    }
    SelectObject(memory_dc, bitmap);
    screen_speed();
    layer_start(draw.t_all);
    choose();
    decoder = h264_open((void *)(((u32)mem + 31) & ~31u), (int)WIDTH, (int)HEIGHT);
    share_start();
    InvalidateRect(live.wnd, NULL, FALSE);
    live.dec = CreateThread(NULL, 65536, live_decode, NULL, 0x10000, NULL);
    if (!live.dec) {
        rpt_s("no thread for the decoder");
        rpt_nl();
        return 0;
    }
    // 251 is what the programs of the factory have: they take turns with us, the network and the touches go first.
    // One step lower (252) the menu takes almost half of the processor away from the picture
    CeSetThreadPriority(live.dec, 251);
    return 1;
}

static void live_end(void) {
    live.stop = 1;
    if (queue.ev) {
        SetEvent(queue.ev);
    }
    if (live.dec) {
        WaitForSingleObject(live.dec, 5000);
        CloseHandle(live.dec);
        live.dec = NULL;
    }
    if (screen_dc) {
        if (memory_dc) {
            DeleteDC(memory_dc);
        }
        if (bitmap) {
            DeleteObject(bitmap);
        }
        ReleaseDC(live.wnd, screen_dc);
        screen_dc = memory_dc = bitmap = NULL;
    }
    if (live.ui) {
        WaitForSingleObject(live.ui, 5000);
        CloseHandle(live.ui);
        live.ui = NULL;
    }
    decoder = NULL;
    share_end();
    layer_end();
}

// A finger that is not there: it goes down, moves in small steps and goes up again
#define SLIDE_STEPS 8u
#define TAP_STEPS   3u // short: holding the home button of CarPlay calls Siri

static void slide_begin(u32 steps, i32 x, i32 y, i32 step) {
    slide.x = x;
    slide.y = y;
    slide.step = step;
    slide.left = steps;
    touch_add(1, x, y);
}

static void slide_step(void) {
    if (!slide.left || touch_queue.n || age(touch_queue.t_move) < 16) {
        return;
    }
    // a real finger goes first
    if (live.down) {
        slide.left = 0;
        return;
    }
    slide.x += slide.step;
    touch_add(--slide.left ? 2 : 0, slide.x, slide.y);
}

// The mode button: the next page of the home screen. In an app, and on the last page, the home button of CarPlay: that
// leads back to the first pages.
static void page_button(void) {
    if (live.down) {
        return;
    }
    if (pages.now && pages.now < pages.count) {
        // between two rows of icons, to the left
        ++slide.pages;
        slide_begin(SLIDE_STEPS, (i32)WIDTH * 8 / 10, (i32)HEIGHT * 47 / 100,
                    -(i32)WIDTH * 55 / 100 / (i32)SLIDE_STEPS);
    } else {
        ++slide.homes;
        slide_begin(TAP_STEPS, (i32)(HOME_BUTTON * WIDTH / picture_w),
                    (i32)((picture_h - HOME_BUTTON) * HEIGHT / picture_h), 0);
    }
}

// Called again and again by the network thread
static int live_step(void) {
    u32 what, x, y;
    mic_send();
    slide_step();
    if (live.shown && !busy_state.t_first) {
        busy_start();
    }
    while (event_channel.c.on && tcp[event_channel.t].state == T_UP && TCP_TX - tcp[event_channel.t].n > 4096) {
        if (live.want_key && (!live.t_key || age(live.t_key) > 1000)) {
            i32 d = p_root();
            live.t_key = GetTickCount();
            ++live.keys;
            p_text(d, "type", "forceKeyFrame");
            if (!event_send()) {
                return 0;
            }
            continue;
        }
        EnterCriticalSection(&queue.cs);
        what = touch_queue.n ? touches[touch_queue.head].what : 9;
        if (what == 2 && age(touch_queue.t_move) < 16) {
            what = 9;
        }
        if (what != 9) {
            x = (u32)touches[touch_queue.head].x;
            y = (u32)touches[touch_queue.head].y;
            touch_queue.head = (touch_queue.head + 1) % 32;
            --touch_queue.n;
        }
        LeaveCriticalSection(&queue.cs);
        if (what == 9) {
            if (slide.left) {
                return 1;
            }
            EnterCriticalSection(&queue.cs);
            x = wheel.n ? wheel.q[wheel.head] : 99;
            if (wheel.n) {
                wheel.head = (wheel.head + 1) % 8;
                --wheel.n;
            }
            LeaveCriticalSection(&queue.cs);
            if (x == 99) {
                return 1;
            }
            wheel.sent += x != PAUSE;
            if (x == 0) {
                y = (u32)(call_there ? phone_button() : open_app("mobilephone:"));
            } else if (x == 5) {
                page_button();
                y = 1;
            } else if (x == 10 || x == 11) {
                y = (u32)siri();
            } else {
                if (x == 3) {
                    sound_again();
                }
                y = (u32)button(MEDIA_ID, x == 3       ? MEDIA_PLAY
                                          : x == PAUSE ? MEDIA_PAUSE
                                          : x == 6     ? MEDIA_NEXT
                                                       : MEDIA_PREVIOUS);
            }
            if (!y) {
                return 0;
            }
            continue;
        }
        if (what == 0 && live.camera) {
            x = (u32)WIDTH / 2;
            y = HEIGHT - 1;
        }
        touch_queue.t_move = GetTickCount();
        ++touch_queue.sent;
        if (!touch(what != 0, x * picture_w / WIDTH, y * picture_h / HEIGHT)) {
            return 0;
        }
    }
    return 1;
}

// sums are kept in microseconds: ticks would overflow after a minute and a half. The counter of the unit sometimes
// steps back a little: that is 0
static u32 us(u32 t) {
    u32 m = draw.freq / 1000;
    if ((i32)t < 0) {
        return 0;
    }
    return m ? t / m * 1000 + t % m * 1000 / m : 0;
}

static u32 per(u32 sum, u32 n) {
    return n ? sum / n : 0;
}

static void ms1(const char *s, u32 v) {
    rpt_s(s);
    rpt_u(v / 1000);
    rpt_c('.');
    rpt_c((char)('0' + v % 1000 / 100));
}

// In how many ms were 95 of 100 pictures decoded, and how many took longer than one picture lasts?
static void report_slowest(void) {
    u32 i, n = 0, slow = 0, limit = 0, lasts = 1000 / live_fps();
    for (i = 0; i < 100; ++i) {
        n += draw.took[i];
        slow += i >= lasts ? draw.took[i] : 0;
        if (!limit && n * 20 >= draw.frames * 19) {
            limit = i + 1;
        }
    }
    rpt_s(", 95 of 100 within ");
    rpt_u(limit);
    rpt_s(", longer than a picture lasts ");
    rpt_u(slow);
}

static void live_report(void) {
    u32 t = draw.t_show - draw.t_first, i;
    rpt_s("SHOWN ");
    rpt_u(live.shown);
    rpt_s(" of ");
    rpt_u(draw.frames);
    rpt_s(" decoded pictures in ");
    rpt_u(t);
    rpt_s(" ms, too late to draw ");
    rpt_u(draw.late);
    rpt_s(", errors ");
    rpt_u(draw.errors);
    rpt_s(", left out ");
    rpt_u(draw.skipped);
    rpt_s(", no room ");
    rpt_u(video.no_room);
    rpt_s(", complete pictures asked for ");
    rpt_u(live.keys);
    rpt_nl();
    ms1("decoding: ", per(draw.decode, draw.frames));
    ms1(" ms per picture, longest ", draw.decode_most);
    report_slowest();
    ms1("; drawing: ", per(draw.draw, live.shown));
    ms1(" ms, longest ", draw.draw_most);
    rpt_s("; blocks drawn ");
    rpt_u(live.shown ? draw.blocks / live.shown : 0);
    rpt_s(" of ");
    rpt_u(draw.w * draw.h);
    rpt_s(" each time");
    rpt_nl();
    rpt_s("picture: asked for ");
    rpt_u(picture_w);
    rpt_s(" x ");
    rpt_u(picture_h);
    rpt_s(", the iPhone sent ");
    rpt_u(draw.w * 16);
    rpt_s(" x ");
    rpt_u(draw.h * 16);
    rpt_nl();
    ms1("of the drawing: colours ", per(draw.convert, live.shown));
    ms1(" ms, screen ", per(draw.draw - draw.convert, live.shown));
    rpt_s(" ms; blocks sent ");
    rpt_u(live.shown ? draw.sent / live.shown : 0);
    rpt_s(", calls ");
    rpt_u(live.shown ? draw.calls / live.shown : 0);
    ms1("; at the start: whole screen ", us(draw.t_all));
    ms1(" ms, 60 single blocks ", us(draw.t_small));
    rpt_s(" ms, one call is worth ");
    rpt_u(draw.call);
    rpt_s(" blocks");
    rpt_nl();
    rpt_s("pictures a second asked for ");
    rpt_u(live_fps());
    rpt_s(", shown in the best second ");
    rpt_u(draw.most_second);
    rpt_s(", drawn into the layer ");
    rpt_u(draw.layered);
    rpt_s(", layer switched on ");
    rpt_u(layer_state.shows);
    rpt_s(" times, memory ");
    rpt_u(layer_state.m.region);
    rpt_s(layer_state.m.at ? " taken" : " not taken");
    rpt_s(", error ");
    rpt_u(layer_state.error);
    ms1(", filling it ", us(layer_state.t_fill));
    rpt_s(" ms");
    rpt_nl();
    convert_report();
    share_report();
    busy_report();
    rpt_s("processor time: decoding and drawing ");
    rpt_u(live.dec ? thread_ms(live.dec) : 0);
    rpt_s(" ms, network and the rest of this thread ");
    rpt_u(thread_ms(CE_CURTHREAD));
    rpt_s(" ms; of these in the system ");
    rpt_u(live.dec ? system_ms(live.dec, 0) : 0);
    rpt_s(" and ");
    rpt_u(system_ms(CE_CURTHREAD, 0));
    rpt_s(" ms");
    rpt_nl();
    rpt_s("from its arrival to the screen: ");
    rpt_u(live.shown ? draw.wait / live.shown : 0);
    rpt_s(" ms, longest ");
    rpt_u(draw.wait_most);
    rpt_s("; behind the iPhone's clock: ");
    rpt_u(live.shown ? draw.lag / live.shown : 0);
    rpt_s(" ms, longest ");
    rpt_u(draw.lag_most);
    rpt_s("; most waiting ");
    rpt_u(queue.most);
    rpt_nl();
    rpt_s("touches sent ");
    rpt_u(touch_queue.sent);
    rpt_s(", dropped ");
    rpt_u(touch_queue.dropped);
    rpt_s("; the panel reported ");
    rpt_u(live.moves);
    rpt_s(" moves in ");
    rpt_u(live.dragged);
    rpt_s(" ms of dragging, longest gap ");
    rpt_u(live.gap_most);
    rpt_s(" ms; reversing camera seen ");
    rpt_u(live.cameras);
    rpt_s(" times");
    rpt_nl();
    rpt_s(button_state.menu ? "the factory menu is running" : "no factory menu");
    if (button_state.menu) {
        rpt_s(", our button window is found ");
        rpt_s(button_state.first ? "first" : "SECOND");
        rpt_s(", messages passed on ");
        rpt_u(button_state.passed);
        rpt_s(", without answer ");
        rpt_u(button_state.stuck);
    }
    rpt_s("; car shown ");
    rpt_u(live.hides);
    rpt_s(" times (");
    rpt_u(live.by_car);
    rpt_s(" with the car in CarPlay), CarPlay shown again ");
    rpt_u(live.shows);
    rpt_s(" (");
    rpt_u(live.by_tab);
    rpt_s(" with the button), covered ");
    rpt_u(live.covered);
    rpt_nl();
    for (i = 0; i < cover_count; ++i) {
        rpt_s("  in front of CarPlay x ");
        rpt_u(covers[i].n);
        rpt_s(": ");
        wide(covers[i].cls, 24);
        rpt_s(" / ");
        wide(covers[i].name, 24);
        rpt_nl();
    }
    cover_count = 0;
    memset(covers, 0, sizeof covers);
    if (!button_state.wnd) {
        rpt_s("wheel buttons: no window for them");
    } else {
        u32 i, k = 0;
        rpt_s("wheel buttons:");
        for (i = 0; i < BUTTONS; ++i) {
            if (wheel.seen[i]) {
                k = 1;
                rpt_s(" code ");
                rpt_u(i);
                rpt_s(" x ");
                rpt_u(wheel.seen[i]);
                rpt_c(',');
            }
        }
        if (wheel.other) {
            rpt_s(" unknown codes x ");
            rpt_u(wheel.other);
            rpt_c(',');
        }
        rpt_s(k ? " passed on " : " none came, passed on ");
        rpt_u(wheel.sent);
        rpt_s(", dropped ");
        rpt_u(wheel.dropped);
        rpt_s("; mode button: next page ");
        rpt_u(slide.pages);
        rpt_s(", home ");
        rpt_u(slide.homes);
        rpt_s("; most pages seen ");
        rpt_u(pages.most);
    }
    rpt_nl();
}
