// The video decoder, written after the standard ITU-T H.264. The numbers in the comments are its chapters.
//
// Compiled on its own, with options for speed. The processor has 16 KB of cache, and every line of 32 bytes that is not
// in it costs as much time as a hundred instructions. So the decoder touches as little memory as it can:
// - A block that did not change is not even copied when the new picture still has it from an earlier one. The numbers
//   in Picture.ids tell.
// - A block is put together in a small tile, and goes into the picture in one piece.
// - Two pixels are computed at once, each in one half of a register.
// - Many blocks are read first, and then they are all drawn: that way the code itself stays in the cache as well.
// The edges between blocks are smoothed one row of blocks later or more, because blocks are predicted from what was
// there before.
//
// Copyright (c) 2026 ewblom. Licence: GPL-3.0, see the file LICENSE. Sources of others: THIRD_PARTY_NOTICES.md.

#include "h264.h"
#include "h264_tables.h"

#define FRAMES    6u // four to predict from, the new one, and the one on the screen
#define MOST_REFS 4u
#define TILE      32   // from one line of a tile to the next
#define ROWS      8    // so many rows of blocks may still have to be smoothed: a power of 2
#define BATCH     1600 // so much is read before it is drawn: the halves of the decoder do not fit in the cache together
#define FULL      4    // what a block counts for that is not skipped
#define FAST      static inline __attribute__((always_inline))
#define APART     static __attribute__((noinline))
#define SHARED    __attribute__((used)) // values_mips.S needs it
#define EVEN      0x00FF00FFu           // every second byte of a word

// what a block is. From INTRA_4 on it is predicted from its neighbours, before that from an earlier picture
enum {
    NONE, // outside the picture
    SKIPPED,
    INTER,
    INTRA_4,
    INTRA_8,
    INTRA_16,
    RAW
};

// the kinds of values, in the numbering of the standard
enum {
    LIGHT_DC,
    LIGHT_AC,
    LIGHT_4,
    COLOUR_DC,
    COLOUR_AC,
    LIGHT_8
};

typedef struct {
    i16 x, y;
} Vector;

typedef struct {
    Picture p;
    u32 number;    // frame_num
    u32 long_term; // its number among the ones that are kept for long
    u32 age;
    u8 kept, for_long; // may be predicted from
    u8 chip_good, planar_good, bordered;
    u8 *chip;
    Picture q; // the same one in the layout of the chip
} Frame;

typedef struct {
    u32 *to, bits, used;
} Writer;

#define CHIP_VALUES_MOST 1200u // bytes that a block can take
#define TEXT_BYTES       (CHIP_VALUES_ROOM + CHIP_VECTORS_ROOM + 4096)
#define CHECKED_FIRST    10u // so many pictures of the chip are compared at first, then one of so many
#define CHECKED_EACH     1000u

// The bits of the headers
typedef struct {
    const u8 *at, *end;
    u32 byte, left, over;
} Bits;

// The arithmetic decoder (9.3.1.2). The offset of the standard is in the upper 9 bits of value, the next bits follow
// it. The range is in the upper 9 bits too
typedef struct {
    const u8 *at, *end;
    u32 value, range;
    i32 count; // how many bits follow the offset
    u32 last;  // the place of the last value of a block
    u32 *to;   // where the next values go
} Reader;

// What a context has learned: where its state is. A state has 8 words: how much of the range the less likely answer
// gets, for each quarter of the range, then the state after the likely answer and after the other one. The likely
// answer itself is bit 5 of the address
typedef u32 Context;
#define STATE_WORDS 8
#ifdef __mips__
#define STATE(r, c) ((const u32 *)(c))
#define NUMBER(p)   ((u32)(p))
#else
// for other processors not the address but the distance from the first one
#define STATE(r, c) ((const u32 *)((const u8 *)first_state + (c)))
#define NUMBER(p)   ((u32)((const u8 *)(p) - (const u8 *)first_state))
static const u32 *first_state;
#endif

// What the blocks to the right and below want to know about a block: about the four 4x4 blocks along that side
typedef struct {
    u8 kind, cbp, big, qp; // big: 8x8 transforms
    u8 dc;                 // bit 0: brightness, 1 and 2: the colours
    u8 coded;              // bits 0-3: which have values
    u8 colour_coded;       // bits 0-1: blue, 2-3: red
    u8 colour_mode;
    i8 ref[2];
    u8 frame[2];
    u8 even; // one vector and one picture for the whole side
    i8 mode[4] __attribute__((aligned(4)));
    u8 diff[4][2]; // how far the vectors were from their prediction
    Vector mv[4];
} Side;

// How strongly edges are smoothed, by their qp: up to which differences, and by how much at most
typedef struct {
    u8 a, b, most[3];
} Strength;

// How the edges of a block are smoothed. A bit for each 4x4 block, line by line: the edge to its left (across) or above
// it (down) has values on one side, or lies between blocks from different places (far)
typedef struct {
    u16 across, down, across_far, down_far;
    u8 kind, left_kind, up_kind; // how strongly where there are values: 0 to 4. left, up: the edges of the block itself
    u8 qp, left_qp, up_qp;
} Edges;

// The block that is being decoded. The 4x4 blocks are numbered line by line
typedef struct {
    // all that a skipped block needs, in one line of the cache
    u32 x, y;
    u16 coded;
    u8 kind, cbp, big, dc, colour_coded, colour_mode, mode_16;
    u8 shape; // 0: one vector for all, and only the first place in mv is set
    u8 sub[4] __attribute__((aligned(4)));
    i8 ref[4];
    Vector mv[16];
    i8 mode[16];
    u8 left, top, corner, right; // may the pixels there be used?
    u8 last[24] __attribute__((
        aligned(4)));  // 16 of brightness, 4 blue, 4 red: the place of the last value and 1, or 0 for none
    i16 first[24];     // the first values, when they came separately
    const u32 *values; // of all blocks, one after the other: see levels_read. For RAW: the pixels
} __attribute__((aligned(32))) Block;

struct Decoder {
    // from the settings of the stream
    u32 ready;
    u32 number_bits, order_kind, order_bits, order_fixed, most_refs, gaps;
    u32 pps_ready, order_extra, refs_usual, smooth_control, constrained, redundant, big_allowed;
    i32 qp_start, colour_shift[2];
    int most_w, most_h;
    u32 w, h; // in blocks

    Frame frames[FRAMES];
    Frame *now, *shown;
    Frame *refs[33]; // one more, for when their order changes
    u32 ref_count, last_number, age, next_id;
    u32 complete; // the last picture had all its blocks, and its end mark right after them
    u8 *planes;

    // the slice
    u32 intra_only, smooth, qp, last_delta;
    u32 quiet; // below this qp nothing is smoothed
    Strength strengths[52];
    u8 colour_qps[2][52];
    u32 states; // the first one
    Reader r;
    Context contexts[460]; // values_mips.S expects them behind the reader

    // around the block
    Side *above; // of the row above, and one more that is outside
    Side left;
    Side corner;
    Edges *edges;                               // of four rows
    Block *b;                                   // the one that is being read
    u8 diff[16][2] __attribute__((aligned(4))); // how far its vectors were from their prediction
    Block batch[BATCH];
    u32 values[(BATCH / FULL + 1) * 384];
    u32 tile_x;     // the block that is still in the tiles, and 1
    i16 spread[64]; // the values of one block in their places, otherwise 0

    u32 state_memory[130 * STATE_WORDS]; // see states_set
    u32 scale_4[52][16], scale_8[52][64];
    u32 chip, chip_bad, chip_begun, chip_kept, chip_pictures, chip_not, outside, fake_wrong, set, count;
    u32 pending_set, pending_count, blocks_checked, blocks_wrong, first_wrong, stopped, stopped_wrong, stopped_first;
    Frame *pending;
    const ChipWork *work;
    ChipWork test_work;
    Writer val, vec;
    Block batch_2[BATCH];
    u32 values_2[(BATCH / FULL + 1) * 384];
    u8 light_area[17 * TILE], colour_area[9 * TILE]; // the tiles, with a border above and to the left
};

typedef struct __attribute__((packed)) {
    u32 v;
} Loose;

FAST u32 word(const u8 *p) {
    return ((const Loose *)p)->v;
}

FAST int clip(int v) {
    return (u32)v > 255 ? (v < 0 ? 0 : 255) : v;
}

FAST int limit(int v, int least, int most) {
    return v < least ? least : v > most ? most : v;
}

FAST int distance(int v) {
    return v < 0 ? -v : v;
}

// ---- the bits of the headers (7.2). A 3 after two zeros is not part of the data

static u32 bit(Bits *b) {
    if (!b->left) {
        if (b->at < b->end && b->at[0] == 3 && !b->at[-1] && !b->at[-2]) {
            ++b->at;
        }
        b->over += b->at >= b->end;
        b->byte = b->at < b->end ? *b->at++ : 0;
        b->left = 8;
    }
    return b->byte >> --b->left & 1;
}

static u32 bits(Bits *b, u32 n) {
    u32 v = 0;
    while (n--) {
        v = v << 1 | bit(b);
    }
    return v;
}

static u32 number(Bits *b) {
    u32 n = 0;
    while (n < 32 && !bit(b)) {
        ++n;
    }
    if (n > 31) {
        b->over = 1;
        return 0;
    }
    return (1u << n) - 1 + bits(b, n);
}

static i32 signed_number(Bits *b) {
    u32 v = number(b);
    return v & 1 ? (i32)(v / 2 + 1) : -(i32)(v / 2);
}

// Is there more than the bit that ends the data?
static int more(const Bits *b) {
    const u8 *end = b->end;
    u32 rest = b->byte & ((1u << b->left) - 1);
    while (end > b->at && !end[-1]) {
        --end;
    }
    if (end == b->at) {
        return (rest & (rest - 1)) != 0;
    }
    return b->left || end > b->at + 1 || *b->at != 0x80;
}

// ---- memory

static u32 up_to(u32 n, u32 unit) {
    return (n + unit - 1) & ~(unit - 1);
}

static u32 frame_bytes(u32 w, u32 h) {
    return up_to(w * 16, 32) * h * 16 + 2 * up_to(w * 8, 32) * h * 8 + up_to(w * h * 4, 32);
}

static void planar_make(const Decoder *d, const Frame *f);
static void planar_need(Decoder *d, Frame *f);

static u32 chip_frame(u32 h) {
    return 1024 * (h * 24 + 144);
}

u32 h264_need(int w, int h) {
    u32 x = (u32)(w + 15) / 16, y = (u32)(h + 15) / 16;
    return up_to(sizeof(Decoder), 32) + up_to((x + 1) * sizeof(Side), 32) + up_to(ROWS * x * sizeof(Edges), 32) +
           FRAMES * frame_bytes(x, y);
}

const Picture *h264_picture(const Decoder *d) {
    return !d->shown ? NULL : d->shown->planar_good ? &d->shown->p : &d->shown->q;
}

const Picture *h264_planar(Decoder *d) {
    if (d->shown) {
        planar_need(d, d->shown);
    }
    return d->shown ? &d->shown->p : NULL;
}

static void chip_places(Decoder *d);

static void size_set(Decoder *d, u32 w, u32 h) {
    u8 *at = d->planes;
    u32 i;
    if (d->w == w && d->h == h) {
        return;
    }
    h264_finish(d);
    d->w = w;
    d->h = h;
    d->now = d->shown = NULL;
    memset(d->frames, 0, sizeof d->frames);
    for (i = 0; i < FRAMES; ++i) {
        Picture *p = &d->frames[i].p;
        p->w = (int)w * 16;
        p->h = (int)h * 16;
        p->stride = (int)up_to(w * 16, 32);
        p->cstride = (int)up_to(w * 8, 32);
        p->y = at;
        p->u = p->y + p->stride * p->h;
        p->v = p->u + p->cstride * p->h / 2;
        p->ids = (u32 *)(p->v + p->cstride * p->h / 2);
        memset(p->ids, 0, w * h * 4);
        at += frame_bytes(w, h);
    }
    d->pending = NULL;
    chip_places(d);
}

// ---- settings of the stream (7.3.2.1)

static int read_sps(Decoder *d, Bits *b) {
    u32 profile = bits(b, 8), i, n, w, h, number_bits, order_kind, order_bits = 0, order_fixed = 0, refs, gaps;
    bits(b, 16);
    number(b);
    if (profile == 100 || profile == 110 || profile == 122) {
        // 4:2:0, 8 bits, no scaling lists
        if (number(b) != 1 || number(b) || number(b) || bit(b) || bit(b)) {
            return -1;
        }
    } else if (profile != 77 && profile != 66) {
        return -1;
    }
    number_bits = number(b) + 4;
    order_kind = number(b);
    if (order_kind == 0) {
        order_bits = number(b) + 4;
    } else if (order_kind == 1) {
        order_fixed = bit(b);
        signed_number(b);
        signed_number(b);
        for (n = number(b), i = 0; i < n && i < 256; ++i) {
            signed_number(b);
        }
    }
    refs = number(b);
    gaps = bit(b);
    w = number(b) + 1;
    h = number(b) + 1;
    if (!bit(b) || b->over || number_bits > 16 || order_kind > 2 || order_bits > 16 || refs > MOST_REFS) {
        return -1;
    }
    if (w > (u32)(d->most_w + 15) / 16 || h > (u32)(d->most_h + 15) / 16) {
        return -1;
    }
    d->number_bits = number_bits;
    d->order_kind = order_kind;
    d->order_bits = order_bits;
    d->order_fixed = order_fixed;
    d->most_refs = refs ? refs : 1;
    d->gaps = gaps;
    size_set(d, w, h);
    d->ready = 1;
    return 0;
}

static int read_pps(Decoder *d, Bits *b) {
    u32 cabac, weighted;
    d->pps_ready = 0;
    number(b);
    number(b);
    cabac = bit(b);
    d->order_extra = bit(b);
    // no groups of slices
    if (!cabac || number(b)) {
        return -1;
    }
    d->refs_usual = number(b) + 1;
    number(b);
    weighted = bit(b);
    bits(b, 2);
    d->qp_start = 26 + signed_number(b);
    signed_number(b);
    d->colour_shift[0] = d->colour_shift[1] = signed_number(b);
    d->smooth_control = bit(b);
    d->constrained = bit(b);
    d->redundant = bit(b);
    d->big_allowed = 0;
    if (weighted || b->over) {
        return -1;
    }
    if (more(b)) {
        d->big_allowed = bit(b);
        if (bit(b)) {
            return -1;
        }
        d->colour_shift[1] = signed_number(b);
    }
    d->pps_ready = 1;
    return 0;
}

// ---- the arithmetic decoder (9.3)

// The next two bytes, where one of them may be the 3 that does not count, or behind the end
SHARED u32 h264_two_bytes(Reader *r);

SHARED u32 h264_two_bytes(Reader *r) {
    const u8 *at = r->at, *end = r->end;
    u32 i, v = 0;
    if (at + 2 <= end && at[0] != 3 && at[1] != 3) {
        r->at = at + 2;
        return (u32)at[0] << 8 | at[1];
    }
    for (i = 0; i < 2; ++i) {
        if (at < end && at[0] == 3 && !at[-1] && !at[-2]) {
            ++at;
        }
        v = v << 8 | (at < end ? *at : 0);
        ++at;
    }
    r->at = at;
    return v;
}

// The state of the reader for a function that keeps it in registers. At least one bit follows the offset at all times
#define READER_TAKE(r)                          \
    u32 value = (r)->value, range = (r)->range; \
    i32 count = (r)->count
#define READER_GIVE(r)   ((r)->value = value, (r)->range = range, (r)->count = count)
#define READER_REFILL(r) (count < 1 ? (value |= h264_two_bytes(r) << (7 - count), count += 16) : 0)

static void reader_start(Reader *r, const u8 *at, const u8 *end) {
    u32 value = 0;
    i32 count = -9;
    r->at = at;
    r->end = end;
    r->range = 510u << 23;
    READER_REFILL(r);
    r->value = value;
    r->count = count;
}

// 9.3.3.2.1: one yes or no, with a context that learns
#define YES(answer, r, context)                 \
    do {                                        \
        Context *c_ = (context);                \
        const u32 *state_ = STATE(r, *c_);      \
        u32 less_ = state_[range >> 29 & 3];    \
        (answer) = *c_ >> 5 & 1;                \
        range -= less_;                         \
        if (value < range) {                    \
            *c_ = state_[4];                    \
            if ((i32)range < 0) {               \
                break;                          \
            }                                   \
            range <<= 1;                        \
            value <<= 1;                        \
            --count;                            \
        } else {                                \
            u32 n_ = (u32)__builtin_clz(less_); \
            value = (value - range) << n_;      \
            range = less_ << n_;                \
            count -= (i32)n_;                   \
            *c_ = state_[5];                    \
            (answer) ^= 1;                      \
        }                                       \
        READER_REFILL(r);                       \
    } while (0)

// 9.3.3.2.3: one bit where both values are as likely
#define EVEN_BIT(answer, r)                                     \
    do {                                                        \
        (answer) = value >= range >> 1;                         \
        value = ((answer) ? value - (range >> 1) : value) << 1; \
        --count;                                                \
        READER_REFILL(r);                                       \
    } while (0)

// Loads the next bits, and passes the answer on
SHARED u32 h264_refilled(Reader *r, u32 answer);

SHARED u32 h264_refilled(Reader *r, u32 answer) {
    r->value |= h264_two_bytes(r) << (7 - r->count);
    r->count += 16;
    return answer;
}

#ifdef __mips__
// values_mips.S
u32 h264_yes(Reader *r, u32 bytes); // how far its context is behind the first one
u32 h264_values_4(Reader *r, Context *used, u32 most, Context *size, Context *largest, const u32 *scale, Context *any);
void h264_values_8(Reader *r, Context *used, const u8 (*contexts)[2], Context *size, Context *largest,
                   const u32 *scale);

FAST u32 yes(Decoder *d, u32 context) {
    return h264_yes(&d->r, context * sizeof(Context));
}
#else
APART u32 yes(Decoder *d, u32 context) {
    Reader *r = &d->r;
    u32 v;
    READER_TAKE(r);
    YES(v, r, d->contexts + context);
    READER_GIVE(r);
    return v;
}
#endif

APART u32 even(Reader *r) {
    u32 half = r->range >> 1, value = r->value, v = value >= half;
    r->value = (v ? value - half : value) << 1;
    return --r->count < 1 ? h264_refilled(r, v) : v;
}

// 9.3.3.2.2.3: does the slice end here, or do raw pixels follow?
APART u32 ends(Decoder *d) {
    Reader *r = &d->r;
    READER_TAKE(r);
    range -= 2u << 23;
    if (value >= range) {
        return 1;
    }
    if ((i32)range >= 0) {
        range <<= 1;
        value <<= 1;
        --count;
        READER_REFILL(r);
    }
    READER_GIVE(r);
    return 0;
}

static void contexts_start(Decoder *d, u32 kind) {
    int qp = limit((int)d->qp, 0, 51), i, v;
    for (i = 0; i < 460; ++i) {
        v = limit((START[kind][i][0] * qp >> 4) + START[kind][i][1], 1, 126);
        d->contexts[i] = d->states + (u32)(v < 64 ? (63 - v) << 1 : (v - 64) << 1 | 1) * STATE_WORDS * 4;
    }
}

// ---- the values of a block (7.3.5.3.3)

// 9.3.2.3: what a value has above 14
SHARED u32 h264_rest(Reader *r);

SHARED u32 h264_rest(Reader *r) {
    u32 v = 0, n = 0;
    while (n < 16 && even(r)) {
        v += 1u << n++;
    }
    while (n--) {
        v += even(r) << n;
    }
    return v;
}

#ifndef __mips__
// The values for these places, the last one first. In a word: the value, already multiplied by its factor, and in the
// low byte two times its place. An odd place means that it is the last word
static void levels_read(Reader *r, const u8 *places, const u8 *p, Context *size, Context *largest, const u32 *scale) {
    Context *one = size + 1, *larger = size + 5;
    u32 b, k, s, v;
    READER_TAKE(r);
    r->last = p[-1];
    do {
        s = v = scale[*--p];
        YES(b, r, one);
        if (!b) {
            if (one != size && one < size + 4) {
                ++one;
            }
        } else {
            for (k = 2; k < 15; ++k) {
                YES(b, r, larger);
                if (!b) {
                    break;
                }
            }
            if (k == 15) {
                READER_GIVE(r);
                k += h264_rest(r);
                value = r->value;
                count = r->count;
            }
            v = k * (s & 0xFFFF0000u) + (s & 255);
            one = size;
            if (larger < largest) {
                ++larger;
            }
        }
        EVEN_BIT(b, r);
        *r->to++ = b ? 2 * (s & 255) - v : v;
    } while (p != places);
    READER_GIVE(r);
    r->to[-1] |= 1;
}

// First whether there are any values, then which places have one, and after each whether it is the last. That has its
// context 61 further. In the large blocks some places share a context
static u32 h264_values_4(Reader *r, Context *used, u32 most, Context *size, Context *largest, const u32 *scale,
                         Context *any) {
    u8 places[16], *p = places;
    u32 i, b;
    READER_TAKE(r);
    YES(b, r, any);
    if (!b) {
        READER_GIVE(r);
        return 0;
    }
    for (i = 0, b = 0; i < most && !b; ++i) {
        YES(b, r, used + i);
        if (b) {
            *p++ = (u8)i;
            YES(b, r, used + 61 + i);
        }
    }
    READER_GIVE(r);
    if (!b) {
        *p++ = (u8)i;
    }
    levels_read(r, places, p, size, largest, scale);
    return 1;
}

static void h264_values_8(Reader *r, Context *used, const u8 (*contexts)[2], Context *size, Context *largest,
                          const u32 *scale) {
    u8 places[64], *p = places;
    u32 i, b;
    READER_TAKE(r);
    for (i = 0, b = 0; i < 63 && !b; ++i) {
        YES(b, r, used + contexts[i][0] / sizeof(Context));
        if (b) {
            *p++ = (u8)i;
            YES(b, r, used + contexts[i][1] / sizeof(Context));
        }
    }
    READER_GIVE(r);
    if (!b) {
        *p++ = (u8)i;
    }
    levels_read(r, places, p, size, largest, scale);
}
#endif

// The answer is the place of the last value and 1, or 0 for none. first: 1 when the first one came earlier. near: are
// there values in the blocks to the left (1) and above (2)?
FAST u32 values_4(Decoder *d, u32 kind, const u32 *scale, u32 first, u32 most, u32 near) {
    static const u8 USED[] = {105, 120, 134, 149, 152};
    static const u16 SIZE[] = {227, 237, 247, 257, 266};
    Context *c = d->contexts, *size = c + SIZE[kind];
    return h264_values_4(&d->r, c + USED[kind], most - 1, size, size + (kind == COLOUR_DC ? 8 : 9), scale + first,
                         c + 85 + 4 * kind + near)
               ? d->r.last + first + 1
               : 0;
}

FAST u32 values_8(Decoder *d, const u32 *scale) {
    Context *c = d->contexts;
    h264_values_8(&d->r, c + 402, PLACE_8, c + 426, c + 435, scale);
    return d->r.last + 1;
}

// The values of one block to their places. The answer is where the next block starts
FAST const u32 *spread(i16 *to, const u32 *from) {
    u32 v;
    do {
        v = *from++;
        *(i16 *)((u8 *)to + (v & 254)) = (i16)(v >> 16);
    } while (!(v & 1));
    return from;
}

// For each qp the factor of each value, times 65536, and two times the place where it belongs
static void scales_set(Decoder *d) {
    u32 qp, i;
    for (qp = 0; qp < 52; ++qp) {
        for (i = 0; i < 16; ++i) {
            d->scale_4[qp][i] = (u32)FACTOR_4[qp % 6][i] << qp / 6 << 16 | ORDER_4[i] * 2u;
        }
        // four times as large as in the standard below 12, because there it rounds
        for (i = 0; i < 64; ++i) {
            u32 f = FACTOR_8[qp % 6][i];
            d->scale_8[qp][i] = (qp < 12 ? f << qp / 6 : f << (qp / 6 - 2)) << 16 | ORDER_8[i] * 2u;
        }
    }
}

// From h264_steps, which has for each state the four sizes and then the two next states
static void states_set(Decoder *d) {
    u32 *to = d->state_memory, i, k;
    while ((__UINTPTR_TYPE__)to & 63) {
        ++to;
    }
#ifndef __mips__
    first_state = to;
#endif
    d->states = NUMBER(to);
    for (i = 0; i < 128; ++i, to += STATE_WORDS) {
        for (k = 0; k < 4; ++k) {
            to[k] = (u32)h264_steps[i + k * 128] << 23;
        }
        for (; k < 6; ++k) {
            to[k] = d->states + h264_steps[i + k * 128] * STATE_WORDS * 4;
        }
    }
}

Decoder *h264_open(void *memory, int w, int h) {
    Decoder *d = memory;
    u8 *at = (u8 *)memory + up_to(sizeof(Decoder), 32);
    u32 x = (u32)(w + 15) / 16;
    memset(d, 0, sizeof *d);
    d->most_w = w;
    d->most_h = h;
    d->above = (Side *)at;
    scales_set(d);
    states_set(d);
    at += up_to((x + 1) * sizeof(Side), 32);
    d->edges = (Edges *)at;
    d->planes = at + up_to(ROWS * x * sizeof(Edges), 32);
    return d;
}

// The same for the values that come first and are not multiplied yet
#define P(i, at) [i] = 1 << 16 | 2 * (at)
static const u32 PLAIN[16] = {P(0, 0), P(1, 4), P(2, 1),  P(3, 2),   P(4, 5),   P(5, 8),   P(6, 12),  P(7, 9),
                              P(8, 6), P(9, 3), P(10, 7), P(11, 10), P(12, 13), P(13, 14), P(14, 11), P(15, 15)};
#undef P

// ---- back from values to differences (8.5)

// Two values are computed at once, one in each half of a word. So that no half is below 0, each has 32768 added.
// Sums of such words have some multiple of that in them. LIFT is a quarter of it: the comments count these
#define LIFT       0x20002000u
#define LIFTED     (4 * LIFT)
#define HALF(v)    ((v) >> 1 & 0x7FFF7FFFu)
#define QUARTER(v) ((v) >> 2 & 0x3FFF3FFFu)
// the last step: rounds and divides by 64
#define DOWN(v, lifts) (((v) + (4u - (lifts)) * LIFT + 0x00200020u) >> 6 & 0x03FF03FFu) - 0x02000200u

APART u32 four_clipped(u32 even, u32 odd) {
    i32 a = (i16)even, b = (i16)odd;
    even -= (u32)a;
    odd -= (u32)b;
    return (u32)clip(a) | (u32)clip(b) << 8 | (u32)clip((i32)even >> 16) << 16 | (u32)clip((i32)odd >> 16) << 24;
}

// Adds to four pixels. even: for the first and the third one, odd: for the others. A sum outside 0 to 255 shows in the
// upper bytes
FAST void add_four(u8 *at, u32 even, u32 odd) {
    u32 p = *(u32 *)at;
    even += p & EVEN;
    odd += p >> 8 & EVEN;
    *(u32 *)at = __builtin_expect(((even | odd) & 0xFF00FF00u) != 0, 0) ? four_clipped(even, odd) : even | odd << 8;
}

// The same value for all of a block
APART void add_dc(u8 *to, int v) {
    u32 both = (u32)((v + 32) >> 6) * 0x00010001u, p, a, b, c, e, k, l, m, n;
    p = *(u32 *)to;
    a = both + (p & EVEN), k = both + (p >> 8 & EVEN);
    p = *(u32 *)(to + TILE);
    b = both + (p & EVEN), l = both + (p >> 8 & EVEN);
    p = *(u32 *)(to + 2 * TILE);
    c = both + (p & EVEN), m = both + (p >> 8 & EVEN);
    p = *(u32 *)(to + 3 * TILE);
    e = both + (p & EVEN), n = both + (p >> 8 & EVEN);
    if (__builtin_expect(((a | b | c | e | k | l | m | n) & 0xFF00FF00u) != 0, 0)) {
        *(u32 *)to = four_clipped(a, k);
        *(u32 *)(to + TILE) = four_clipped(b, l);
        *(u32 *)(to + 2 * TILE) = four_clipped(c, m);
        *(u32 *)(to + 3 * TILE) = four_clipped(e, n);
        return;
    }
    *(u32 *)to = a | k << 8;
    *(u32 *)(to + TILE) = b | l << 8;
    *(u32 *)(to + 2 * TILE) = c | m << 8;
    *(u32 *)(to + 3 * TILE) = e | n << 8;
}

// The same for four lines, when at least one of the sums is outside. They are in the place of the values
APART void block_clipped(u8 *to, i16 *values) {
    u32 *sum = (u32 *)values, i;
    for (i = 0; i < 4; ++i, ++sum, to += TILE) {
        *(u32 *)to = four_clipped(sum[0], sum[4]);
        sum[0] = sum[4] = 0;
    }
}

// 8.5.12.2. The values lie column by column, so a word holds two lines of one column. After the first half a word holds
// two columns of one line
APART void add_4(u8 *to, i16 *values) {
    u32 *c = (u32 *)values, a, b, e, f, t0, t1, t2, t3, w0, w1, w2, w3, x0, x1, x2, x3, p;
    // columns, for two lines. The sums come out with 4 lifts
#define LINES(c0, c1, c2, c3)                                                                                   \
    w0 = (c0) ^ LIFTED, w1 = (c1) ^ LIFTED, w2 = (c2) ^ LIFTED, w3 = (c3) ^ LIFTED;                             \
    a = w0 + w2 - 4 * LIFT, b = w0 - w2 + 4 * LIFT, e = HALF(w1) - w3 + 2 * LIFT, f = w1 + HALF(w3) - 6 * LIFT; \
    t0 = a + f, t1 = b + e, t2 = b - e, t3 = a - f
    // lines, for two columns
#define COLUMNS(c0, c1, c2, c3)                                                 \
    a = (c0) + (c2), b = (c0) - (c2), e = HALF(c1) - (c3), f = (c1) + HALF(c3); \
    t0 = DOWN(a + f, 14), t1 = DOWN(b + e, (u32) - 2), t2 = DOWN(b - e, 2), t3 = DOWN(a - f, 2)
    LINES(c[1], c[3], c[5], c[7]);
    x2 = (t0 & 0xFFFF) | t2 << 16;
    x3 = t0 >> 16 | (t2 & 0xFFFF0000u);
    c[5] = (t1 & 0xFFFF) | t3 << 16;
    c[7] = t1 >> 16 | (t3 & 0xFFFF0000u);
    LINES(c[0], c[2], c[4], c[6]);
    x0 = (t0 & 0xFFFF) | t2 << 16;
    x1 = t0 >> 16 | (t2 & 0xFFFF0000u);
    c[4] = (t1 & 0xFFFF) | t3 << 16;
    c[6] = t1 >> 16 | (t3 & 0xFFFF0000u);
    COLUMNS(x0, x1, x2, x3);
    x0 = t0, x1 = t1, x2 = t2, x3 = t3;
    COLUMNS(c[4], c[6], c[5], c[7]);
#undef LINES
#undef COLUMNS
    p = *(u32 *)to;
    x0 += p & EVEN, t0 += p >> 8 & EVEN;
    p = *(u32 *)(to + TILE);
    x1 += p & EVEN, t1 += p >> 8 & EVEN;
    p = *(u32 *)(to + 2 * TILE);
    x2 += p & EVEN, t2 += p >> 8 & EVEN;
    p = *(u32 *)(to + 3 * TILE);
    x3 += p & EVEN, t3 += p >> 8 & EVEN;
    if (__builtin_expect(((x0 | x1 | x2 | x3 | t0 | t1 | t2 | t3) & 0xFF00FF00u) != 0, 0)) {
        c[0] = x0, c[1] = x1, c[2] = x2, c[3] = x3, c[4] = t0, c[5] = t1, c[6] = t2, c[7] = t3;
        block_clipped(to, values);
        return;
    }
    *(u32 *)to = x0 | t0 << 8;
    *(u32 *)(to + TILE) = x1 | t1 << 8;
    *(u32 *)(to + 2 * TILE) = x2 | t2 << 8;
    *(u32 *)(to + 3 * TILE) = x3 | t3 << 8;
    c[0] = c[1] = c[2] = c[3] = c[4] = c[5] = c[6] = c[7] = 0;
}

// 8.5.13: eight values from one line into t, with the order of the columns 0 2 1 3 4 6 5 7
FAST void eight(i16 *t, i16 *c, int few) {
    int c0 = c[0], c1 = c[1], c2 = c[2], c3 = c[3], c4 = few ? 0 : c[4], c5 = few ? 0 : c[5], c6 = few ? 0 : c[6];
    int c7 = few ? 0 : c[7];
    int e0 = c0 + c4, e2 = c0 - c4, e4 = (c2 >> 1) - c6, e6 = c2 + (c6 >> 1);
    int e1 = c5 - c3 - c7 - (c7 >> 1), e3 = c1 + c7 - c3 - (c3 >> 1);
    int e5 = c7 - c1 + c5 + (c5 >> 1), e7 = c3 + c5 + c1 + (c1 >> 1);
    int f0 = e0 + e6, f2 = e2 + e4, f4 = e2 - e4, f6 = e0 - e6;
    int f1 = e1 + (e7 >> 2), f3 = e3 + (e5 >> 2), f5 = (e3 >> 2) - e5, f7 = e7 - (e1 >> 2);
    u32 *zero = (u32 *)c;
    zero[0] = zero[1] = 0;
    if (!few) {
        zero[2] = zero[3] = 0;
    }
    t[0] = (i16)(f0 + f7);
    t[2] = (i16)(f2 + f5);
    t[1] = (i16)(f4 + f3);
    t[3] = (i16)(f6 + f1);
    t[4] = (i16)(f6 - f1);
    t[6] = (i16)(f4 - f3);
    t[5] = (i16)(f2 - f5);
    t[7] = (i16)(f0 - f7);
}

// The same downwards, for two columns at once
FAST void eight_down(u32 *w, int few) {
    u32 w0 = w[0] ^ LIFTED, w1 = w[4] ^ LIFTED, w2 = w[8] ^ LIFTED, w3 = w[12] ^ LIFTED;
    u32 w4 = few ? LIFTED : w[16] ^ LIFTED, w5 = few ? LIFTED : w[20] ^ LIFTED;
    u32 w6 = few ? LIFTED : w[24] ^ LIFTED, w7 = few ? LIFTED : w[28] ^ LIFTED;
    u32 e0 = w0 + w4 /* 8 */, e2 = w0 - w4 /* 0 */, e4 = HALF(w2) - w6 /* -2 */, e6 = w2 + HALF(w6) /* 6 */;
    // these four with 4
    u32 e1 = w5 - w3 - w7 - HALF(w7) + 10 * LIFT, e3 = w1 + w7 - w3 - HALF(w3) + 2 * LIFT;
    u32 e5 = w7 - w1 + w5 + HALF(w5) - 2 * LIFT, e7 = w3 + w5 + w1 + HALF(w1) - 10 * LIFT;
    u32 f0 = e0 + e6 /* 14 */, f2 = e2 + e4 /* -2 */, f4 = e2 - e4 /* 2 */, f6 = e0 - e6 /* 2 */;
    u32 f1 = e1 + QUARTER(e7) /* 5 */, f3 = e3 + QUARTER(e5) /* 5 */, f5 = QUARTER(e3) - e5 /* -3 */;
    u32 f7 = e7 - QUARTER(e1) /* 3 */;
    w[0] = DOWN(f0 + f7, 17);
    w[4] = DOWN(f2 + f5, (u32)-5);
    w[8] = DOWN(f4 + f3, 7);
    w[12] = DOWN(f6 + f1, 7);
    w[16] = DOWN(f6 - f1, (u32)-3);
    w[20] = DOWN(f4 - f3, (u32)-3);
    w[24] = DOWN(f2 - f5, 1);
    w[28] = DOWN(f0 - f7, 11);
}

// few: only the first four values of the first four lines are not 0
FAST void add_8(u8 *to, i16 *c, int few) {
    u32 t[32], i;
    for (i = 0; i < (few ? 4u : 8u); ++i) {
        eight((i16 *)(t + 4 * i), c + 8 * i, few);
    }
    for (i = 0; i < 4; ++i) {
        eight_down(t + i, few);
    }
    for (i = 0; i < 8; ++i, to += TILE) {
        add_four(to, t[4 * i], t[4 * i + 1]);
        add_four(to + 4, t[4 * i + 2], t[4 * i + 3]);
    }
}

APART void add_8_few(u8 *to, i16 *c) {
    add_8(to, c, 1);
}

APART void add_8_all(u8 *to, i16 *c) {
    add_8(to, c, 0);
}

// ---- prediction from the neighbours (8.3). The tile has a border with the pixels around the block

FAST void row_copy(u8 *to, const u8 *from, int n) {
    *(u32 *)to = word(from);
    if (n == 8) {
        *(u32 *)(to + 4) = word(from + 4);
    }
}

static void fill(u8 *p, int n, int v) {
    u32 w = (u32)v * 0x01010101u;
    int x, y;
    for (y = 0; y < n; ++y, p += TILE) {
        for (x = 0; x < n; x += 4) {
            *(u32 *)(p + x) = w;
        }
    }
}

// The four or eight pixels at p in one direction. z: the pixels around it as one line, from the lower left over the
// corner z[0] to the upper right. In every direction the lines of the block are pieces of one or two longer lines
APART void slanted(u8 *p, int n, const u8 *z, int mode) {
    u8 line[2][8 + 24], *a = line[0] + 8, *b = line[1] + 8;
    int i;
#define TWO(k)   (u8)((z[k] + z[(k) + 1] + 1) >> 1)
#define THREE(k) (u8)((z[(k) - 1] + 2 * z[k] + z[(k) + 1] + 2) >> 2)
    switch (mode) {
    case 3: // down to the left
        for (i = 0; i < 2 * n - 1; ++i) {
            a[i] = THREE(i + 2);
        }
        for (i = 0; i < n; ++i, p += TILE) {
            row_copy(p, a + i, n);
        }
        return;
    case 4: // down to the right
        for (i = 1 - n; i < n; ++i) {
            a[i] = THREE(i);
        }
        for (i = 0; i < n; ++i, p += TILE) {
            row_copy(p, a - i, n);
        }
        return;
    case 5: // more down than right
        for (i = 0; i < n; ++i) {
            a[i] = TWO(i);
            b[i] = THREE(i);
        }
        for (i = 1; i < n / 2; ++i) {
            a[-i] = THREE(1 - 2 * i);
            b[-i] = THREE(-2 * i);
        }
        for (i = 0; i < n / 2; ++i, p += 2 * TILE) {
            row_copy(p, a - i, n);
            row_copy(p + TILE, b - i, n);
        }
        return;
    case 7: // down, a little to the left
        for (i = 0; i < n + n / 2 - 1; ++i) {
            a[i] = TWO(i + 1);
            b[i] = THREE(i + 2);
        }
        for (i = 0; i < n / 2; ++i, p += 2 * TILE) {
            row_copy(p, a + i, n);
            row_copy(p + TILE, b + i, n);
        }
        return;
    case 6: // more right than down
        a = line[0] + 2 * n - 2;
        for (i = 0; i < n; ++i) {
            a[-2 * i] = TWO(-i - 1);
            a[1 - 2 * i] = THREE(-i);
        }
        for (i = 2; i < n; ++i) {
            a[i] = THREE(i - 1);
        }
        for (i = 0; i < n; ++i, p += TILE) {
            row_copy(p, a - 2 * i, n);
        }
        return;
    default: // up to the right
        for (i = 0; i < n + n / 2 - 1; ++i) {
            a[2 * i] = TWO(-2 - i);
            a[2 * i + 1] = THREE(-2 - i);
        }
        for (i = 0; i < n; ++i, p += TILE) {
            row_copy(p, a + 2 * i, n);
        }
    }
}

// 8.3.2.2.1: the neighbours of large blocks are smoothed first. q: as they are
static void neighbours_smooth(u8 *z, const u8 *q, int left, int top, int corner) {
    int i;
    if (top) {
        z[1] = (u8)((corner ? q[0] + 2 * q[1] + q[2] + 2 : 3 * q[1] + q[2] + 2) >> 2);
        for (i = 2; i < 16; ++i) {
            z[i] = (u8)((q[i - 1] + 2 * q[i] + q[i + 1] + 2) >> 2);
        }
        z[16] = (u8)((q[15] + 3 * q[16] + 2) >> 2);
    }
    if (left) {
        z[-1] = (u8)((corner ? q[0] + 2 * q[-1] + q[-2] + 2 : 3 * q[-1] + q[-2] + 2) >> 2);
        for (i = 2; i < 8; ++i) {
            z[-i] = (u8)((q[1 - i] + 2 * q[-i] + q[-1 - i] + 2) >> 2);
        }
        z[-8] = (u8)((q[-7] + 3 * q[-8] + 2) >> 2);
    }
    if (corner) {
        z[0] = (u8)(top && left ? (q[1] + 2 * q[0] + q[-1] + 2) >> 2 : (3 * q[0] + q[top ? 1 : -1] + 2) >> 2);
    }
}

// n: 4 or 8 pixels. left, top, corner, right: which neighbours there are
APART void predict_small(u8 *p, int n, int mode, int left, int top, int corner, int right) {
    u8 smooth[16 + 20], raw[16 + 20], *z = smooth + 16, *q = n == 8 ? raw + 16 : z;
    int i, sum = 0;
#ifdef __clang_analyzer__
    // it cannot see that modes_allowed refuses the modes whose neighbours are missing
    memset(smooth, 0, sizeof smooth);
    memset(raw, 0, sizeof raw);
#endif
    if (top) {
        *(Loose *)(q + 1) = *(const Loose *)(p - TILE);
        *(Loose *)(q + 5) = *(const Loose *)(p - TILE + 4);
        if (n == 8 && right) {
            *(Loose *)(q + 9) = *(const Loose *)(p - TILE + 8);
            *(Loose *)(q + 13) = *(const Loose *)(p - TILE + 12);
        } else if (!right) {
            for (i = n; i < 2 * n; ++i) {
                q[1 + i] = p[n - 1 - TILE];
            }
        }
    }
    if (left) {
        for (i = 0; i < n; ++i) {
            q[-1 - i] = p[i * TILE - 1];
        }
    }
    q[0] = p[-1 - TILE];
    if (n == 8) {
        neighbours_smooth(z, q, left, top, corner);
    }
    if (mode == 0) {
        for (i = 0; i < n; ++i) {
            row_copy(p + i * TILE, z + 1, n);
        }
    } else if (mode == 1) {
        for (i = 0; i < n; ++i, p += TILE) {
            u32 w = z[-1 - i] * 0x01010101u;
            *(u32 *)p = w;
            if (n == 8) {
                *(u32 *)(p + 4) = w;
            }
        }
    } else if (mode == 2) {
        for (i = 1; i <= n; ++i) {
            sum += (top ? z[i] : 0) + (left ? z[-i] : 0);
        }
        i = n == 8 ? 3 : 2;
        fill(p, n, top && left ? (sum + n) >> (i + 1) : top || left ? (sum + n / 2) >> i : 128);
    } else {
        // the last pixel goes on
        z[2 * n + 1] = z[2 * n];
        for (i = n + 1; mode == 8 && i <= n + n / 2 + 2; ++i) {
            z[-i] = z[-n];
        }
        slanted(p, n, z, mode);
    }
}

// 8.3.3.4 and 8.3.4.4: a slope over the whole block
static void slope(u8 *p, int n, int factor) {
    int half = n / 2, a = 16 * (p[(n - 1) * TILE - 1] + p[n - 1 - TILE]), b = 0, c = 0, x, y;
    for (x = 1; x <= half; ++x) {
        b += x * (p[half - 1 + x - TILE] - p[half - 1 - x - TILE]);
        c += x * (p[(half - 1 + x) * TILE - 1] - p[(half - 1 - x) * TILE - 1]);
    }
    b = (factor * b + 32) >> 6;
    c = (factor * c + 32) >> 6;
    a += 16 - (half - 1) * (b + c);
    for (y = 0; y < n; ++y, p += TILE, a += c) {
        int v = a;
        for (x = 0; x < n; ++x, v += b) {
            p[x] = (u8)clip(v >> 5);
        }
    }
}

static u32 sum_top(const u8 *p, int n) {
    u32 s = 0;
    for (p -= TILE; n; n -= 4, p += 4) {
        u32 w = *(const u32 *)p;
        s += (w & EVEN) + (w >> 8 & EVEN);
    }
    return (s & 0xFFFF) + (s >> 16);
}

static u32 sum_left(const u8 *p, int n) {
    u32 s = 0;
    for (; n; n -= 4, p += 4 * TILE) {
        s += (u32)p[-1] + p[TILE - 1] + p[2 * TILE - 1] + p[3 * TILE - 1];
    }
    return s;
}

static void lines(u8 *p, int n, int down) {
    const u32 *top = (const u32 *)(p - TILE);
    int x, y;
    for (y = 0; y < n; ++y, p += TILE) {
        u32 w = p[-1] * 0x01010101u;
        for (x = 0; x < n; x += 4) {
            *(u32 *)(p + x) = down ? top[x / 4] : w;
        }
    }
}

// n: 16, or 8 for a colour. mode in the numbering for colours: mean, from the left, from above, slope
FAST void fill_4(u8 *p, u32 v) {
    v *= 0x01010101u;
    *(u32 *)p = *(u32 *)(p + TILE) = *(u32 *)(p + 2 * TILE) = *(u32 *)(p + 3 * TILE) = v;
}

APART void predict_large(u8 *p, int n, u32 mode, int left, int top) {
    u32 s, a, b, e, f;
    if (mode == 1 || mode == 2) {
        lines(p, n, mode == 2);
    } else if (mode == 3) {
        slope(p, n, n == 16 ? 5 : 34);
    } else if (n == 16) {
        s = (top ? sum_top(p, 16) : 0) + (left ? sum_left(p, 16) : 0);
        fill(p, 16, (int)(top && left ? (s + 16) >> 5 : top || left ? (s + 8) >> 4 : 128));
    } else {
        // 8.3.4.1: each quarter has its own mean. a, b: from above, e, f: from the left
        a = b = e = f = 256;
        if (top) {
            a = e = sum_top(p, 4);
            b = f = sum_top(p + 4, 4);
        }
        if (left) {
            e = sum_left(p, 4);
            f = sum_left(p + 4 * TILE, 4);
            if (!top) {
                a = b = 0;
                fill_4(p, (e + 2) >> 2), fill_4(p + 4, (e + 2) >> 2);
                fill_4(p + 4 * TILE, (f + 2) >> 2), fill_4(p + 4 * TILE + 4, (f + 2) >> 2);
                return;
            }
        } else {
            fill_4(p, (a + 2) >> 2), fill_4(p + 4, (b + 2) >> 2);
            fill_4(p + 4 * TILE, (a + 2) >> 2), fill_4(p + 4 * TILE + 4, (b + 2) >> 2);
            if (!top) {
                fill(p, 8, 128);
            }
            return;
        }
        fill_4(p, (a + e + 4) >> 3), fill_4(p + 4, (b + 2) >> 2);
        fill_4(p + 4 * TILE, (f + 2) >> 2), fill_4(p + 4 * TILE + 4, (b + f + 4) >> 3);
    }
}

// ---- prediction from an earlier picture (8.4.2)

// 8.4.2.2.1: six pixels to the one between them. Each word holds two, and so does the answer. The sum is always above 0
// thanks to BIAS, and a result from 0 to 255 has 256 added
#define BIAS 0x20102010u

APART u32 two_clipped(u32 t) {
    int a = (int)(t & 0x7FF) - 256, b = (int)(t >> 16 & 0x7FF) - 256;
    return (u32)clip(a) | (u32)clip(b) << 16;
}

FAST u32 between(u32 a, u32 b, u32 c, u32 d, u32 e, u32 f) {
    u32 t = (((c + d) * 4 - b - e) * 5 + a + f + BIAS) >> 5 & 0x07FF07FFu;
    return __builtin_expect((t & 0x07000700u) == 0x01000100u, 1) ? t & EVEN : two_clipped(t);
}

FAST u32 between_4(u32 a, u32 b, u32 c, u32 d, u32 e, u32 f) {
    return between(a & EVEN, b & EVEN, c & EVEN, d & EVEN, e & EVEN, f & EVEN) |
           between(a >> 8 & EVEN, b >> 8 & EVEN, c >> 8 & EVEN, d >> 8 & EVEN, e >> 8 & EVEN, f >> 8 & EVEN) << 8;
}

// the mean of four pixels each
FAST u32 mean(u32 a, u32 b) {
    return (a | b) - ((a ^ b) >> 1 & 0x7F7F7F7Fu);
}

// mix: the mean with what is there already
FAST void put(u8 *to, u32 v, int mix) {
    u32 *t = (u32 *)to;
    *t = mix ? mean(*t, v) : v;
}

// Line by line: words of one line that follow each other go to memory together
FAST void whole(u8 *to, int line, const u8 *from, int stride, int w, int h, int mix) {
    for (; h; --h, to += line, from += stride) {
        put(to, word(from), mix);
        if (w > 4) {
            put(to + 4, word(from + 4), mix);
        }
        if (w > 8) {
            put(to + 8, word(from + 8), mix);
            put(to + 12, word(from + 12), mix);
        }
    }
}

// Every second pixel of a word is what the word one further has as its first pixels. So of the seven pairs that four
// new pixels need, three are there already
#define PAIRS_START(p)                                                        \
    u32 v_ = word((p) - 2), a = v_ & EVEN, b = v_ >> 8 & EVEN, c, d, e, f, g; \
    v_ = word(p);                                                             \
    c = v_ & EVEN;                                                            \
    d = v_ >> 8 & EVEN
#define PAIRS_NEXT(p)   \
    v_ = word((p) + 2); \
    e = v_ & EVEN;      \
    f = v_ >> 8 & EVEN; \
    v_ = word((p) + 4); \
    g = v_ & EVEN
#define PAIRS_MOVE() (a = e, b = f, c = g, d = v_ >> 8 & EVEN)

FAST void sideways(u8 *to, int line, const u8 *from, int stride, int w, int h, int mix) {
    line -= w;
    stride -= w;
    for (; h; --h, to += line, from += stride) {
        const u8 *end = from + w;
        PAIRS_START(from);
        for (;;) {
            PAIRS_NEXT(from);
            put(to, between(a, b, c, d, e, f) | between(b, c, d, e, f, g) << 8, mix);
            from += 4;
            to += 4;
            if (from == end) {
                break;
            }
            PAIRS_MOVE();
        }
    }
}

FAST void downwards(u8 *to, int line, const u8 *from, int stride, int w, int h, int mix) {
    int x, y;
    for (x = 0; x < w; x += 4) {
        const u8 *p = from + x - 2 * stride;
        u8 *t = to + x;
        u32 a = word(p), b = word(p + stride), c = word(p + 2 * stride), e = word(p + 3 * stride);
        u32 f = word(p + 4 * stride), g;
        p += 5 * stride;
        for (y = h; y; --y, t += line, p += stride) {
            g = word(p);
            put(t, between_4(a, b, c, e, f, g), mix);
            a = b;
            b = c;
            c = e;
            e = f;
            f = g;
        }
    }
}

APART void copy_new(u8 *to, int line, const u8 *from, int stride, int w, int h) {
    whole(to, line, from, stride, w, h, 0);
}

APART void copy_mix(u8 *to, int line, const u8 *from, int stride, int w, int h) {
    whole(to, line, from, stride, w, h, 1);
}

APART void sideways_new(u8 *to, int line, const u8 *from, int stride, int w, int h) {
    sideways(to, line, from, stride, w, h, 0);
}

APART void sideways_mix(u8 *to, int line, const u8 *from, int stride, int w, int h) {
    sideways(to, line, from, stride, w, h, 1);
}

APART void downwards_new(u8 *to, int line, const u8 *from, int stride, int w, int h) {
    downwards(to, line, from, stride, w, h, 0);
}

APART void downwards_mix(u8 *to, int line, const u8 *from, int stride, int w, int h) {
    downwards(to, line, from, stride, w, h, 1);
}

// between four pixels: first sideways without rounding, then downwards
APART void middle(u8 *to, int line, const u8 *from, int stride, int w, int h) {
    u32 t[21 * 8]; // of four pixels first 0 and 2, then 1 and 3
    u32 *q = t;
    int x, y;
    from -= 2 * stride;
    stride -= w;
    for (y = h + 5; y; --y, q += 8 - w / 2, from += stride) {
        const u8 *end = from + w;
        PAIRS_START(from);
        for (;;) {
            PAIRS_NEXT(from);
            q[0] = ((c + d) * 4 - b - e) * 5 + a + f + BIAS;
            q[1] = ((d + e) * 4 - c - f) * 5 + b + g + BIAS;
            from += 4;
            q += 2;
            if (from == end) {
                break;
            }
            PAIRS_MOVE();
        }
    }
    for (x = 0; x < w; ++x) {
        const u16 *r = (const u16 *)t + (x & ~3) + (x >> 1 & 1) + (x & 1) * 2;
        u8 *z = to + x;
        int a = r[0], b = r[16], c = r[32], d = r[48], e = r[64], f;
        // four at once: then nothing has to move from one to the next
#define ROW(a, b, c, d, e, f, k)                                                     \
    f = r[80 + 16 * (k)];                                                            \
    a = (((c + d) * 4 - b - e) * 5 + a + f - 32 * (int)(BIAS & 0xFFFF) + 512) >> 10; \
    z[(k) * line] = (u8)(__builtin_expect((u32)a > 255, 0) ? ~a >> 31 : a)
        for (y = h; y; y -= 4, z += 4 * line, r += 64) {
            int g, i, j;
            ROW(a, b, c, d, e, f, 0);
            ROW(b, c, d, e, f, g, 1);
            ROW(c, d, e, f, g, i, 2);
            ROW(d, e, f, g, i, j, 3);
            a = e;
            b = f;
            c = g;
            d = i;
            e = j;
        }
#undef ROW
    }
}

// 8.4.2.2.1: dx, dy in quarters of a pixel
static void light_part(u8 *to, int line, const u8 *from, int stride, int dx, int dy, int w, int h) {
    const u8 *right = from + (dx == 3), *below = from + (dy == 3 ? stride : 0);
    if (!dx && !dy) {
        copy_new(to, line, from, stride, w, h);
    } else if (!dy) {
        sideways_new(to, line, from, stride, w, h);
        if (dx != 2) {
            copy_mix(to, line, right, stride, w, h);
        }
    } else if (!dx) {
        downwards_new(to, line, from, stride, w, h);
        if (dy != 2) {
            copy_mix(to, line, below, stride, w, h);
        }
    } else if (dx == 2 || dy == 2) {
        middle(to, line, from, stride, w, h);
        if (dy != 2) {
            sideways_mix(to, line, below, stride, w, h);
        } else if (dx != 2) {
            downwards_mix(to, line, right, stride, w, h);
        }
    } else {
        sideways_new(to, line, below, stride, w, h);
        downwards_mix(to, line, right, stride, w, h);
    }
}

// 8.4.2.2.2: dx, dy in eighths of a pixel. w: 2, 4 or 8
// Between two lines, or two columns: apart is the distance from a pixel to the other one, d how far, in eighths
FAST void colour_one_way(u8 *to, int line, const u8 *from, int stride, u32 d, int w, int h, int down) {
    int x, y;
    for (x = 0; x < w; x += 4) {
        const u8 *p = from + x;
        u8 *t = to + x;
        u32 a = word(p), even = a & EVEN, odd = a >> 8 & EVEN, e, o, v;
        for (y = h; y; --y, t += line) {
            p += stride;
            if (down) {
                a = word(p);
                e = a & EVEN;
                o = a >> 8 & EVEN;
            } else {
                e = odd;
                o = word(p - stride + 1) >> 8 & EVEN;
            }
            v = (even * 8 + (e - even) * d + 0x00040004u) >> 3 & EVEN;
            v |= (odd * 8 + (o - odd) * d + 0x00040004u) << 5 & ~EVEN;
            if (w == 2) {
                *(u16 *)t = (u16)v;
            } else {
                *(u32 *)t = v;
            }
            if (down) {
                even = e;
                odd = o;
            } else if (y > 1) {
                a = word(p);
                even = a & EVEN;
                odd = a >> 8 & EVEN;
            }
        }
    }
}

APART void colour_down(u8 *to, int line, const u8 *from, int stride, u32 d, int w, int h) {
    colour_one_way(to, line, from, stride, d, w, h, 1);
}

APART void colour_across(u8 *to, int line, const u8 *from, int stride, u32 d, int w, int h) {
    colour_one_way(to, line, from, stride, d, w, h, 0);
}

APART void colour_part(u8 *to, int line, const u8 *from, int stride, u32 dx, u32 dy, int w, int h) {
    int x, y;
    if (!(dx | dy) && w > 2) {
        copy_new(to, line, from, stride, w, h);
        return;
    }
    if (!dx) {
        colour_down(to, line, from, stride, dy, w, h);
        return;
    }
    if (!dy) {
        colour_across(to, line, from, stride, dx, w, h);
        return;
    }
    for (x = 0; x < w; x += 4) {
        const u8 *p = from + x;
        u8 *t = to + x;
        u32 a = word(p), b = word(p + 1), even, odd, v;
        // eight times the value between a and b
        u32 e = (a & EVEN) * 8 + ((b & EVEN) - (a & EVEN)) * dx;
        u32 o = (a >> 8 & EVEN) * 8 + ((b >> 8 & EVEN) - (a >> 8 & EVEN)) * dx;
        for (y = h; y; --y, t += line) {
            p += stride;
            a = word(p);
            b = word(p + 1);
            even = (a & EVEN) * 8 + ((b & EVEN) - (a & EVEN)) * dx;
            odd = (a >> 8 & EVEN) * 8 + ((b >> 8 & EVEN) - (a >> 8 & EVEN)) * dx;
            v = (e * 8 + (even - e) * dy + 0x00200020u) >> 6 & EVEN;
            v |= (o * 8 + (odd - o) * dy + 0x00200020u) << 2 & ~EVEN;
            if (w == 2) {
                *(u16 *)t = (u16)v;
            } else {
                *(u32 *)t = v;
            }
            e = even;
            o = odd;
        }
    }
}

// Where the block goes: into the tiles, or straight into the picture
typedef struct {
    u8 *light, *colour[2];
    int line, colour_line;
} Target;

FAST void target_set(Target *t, const Decoder *d, const Block *b) {
    const Picture *p = &d->now->p;
    u32 at = b->y * 8 * (u32)p->cstride + b->x * 8;
    t->light = p->y + b->y * 16 * (u32)p->stride + b->x * 16;
    t->colour[0] = p->u + at;
    t->colour[1] = p->v + at;
    t->line = p->stride;
    t->colour_line = p->cstride;
}

// A piece of a picture whose edges go on forever
APART void patch(u8 *to, const u8 *plane, int stride, int most_x, int most_y, int x, int y, int w, int h) {
    int i, k;
    for (k = 0; k < h; ++k, to += TILE) {
        const u8 *from = plane + limit(y + k, 0, most_y) * stride;
        if (x >= 0 && x + w - 1 <= most_x) {
            for (i = 0; i < w; i += 4) {
                *(u32 *)(to + i) = word(from + x + i);
            }
            continue;
        }
        for (i = 0; i < w; i += 4) {
            if (x + i >= 0 && x + i + 3 <= most_x) {
                *(u32 *)(to + i) = word(from + x + i);
            } else {
                to[i] = from[limit(x + i, 0, most_x)];
                to[i + 1] = from[limit(x + i + 1, 0, most_x)];
                to[i + 2] = from[limit(x + i + 2, 0, most_x)];
                to[i + 3] = from[limit(x + i + 3, 0, most_x)];
            }
        }
    }
}

FAST u8 *light_tile(Decoder *d) {
    return d->light_area + TILE + 8;
}

// blue. Red lies 16 further to the right
FAST u8 *colour_tile(Decoder *d) {
    return d->colour_area + TILE + 8;
}

// Is it computed from what is in the target already?
FAST int mixes(Vector v) {
    return (v.x | v.y) & 1;
}

// A part of the block, in pixels of brightness: x, y, w, h
APART void part(const Block *b, const Target *t, const Picture *from, Vector v, int x, int y, int w, int h) {
    u8 edge[21 * TILE] __attribute__((aligned(4)));
    int px = (int)b->x * 16 + x + (v.x >> 2), py = (int)b->y * 16 + y + (v.y >> 2), stride = from->stride, i;
    const u8 *p = from->y + py * stride + px;
    int cx = (int)b->x * 8 + x / 2 + (v.x >> 3), cy = (int)b->y * 8 + y / 2 + (v.y >> 3);
    if (px < 2 || py < 2 || px + w + 3 > from->w || py + h + 3 > from->h) {
        patch(edge, from->y, stride, from->w - 1, from->h - 1, px - 2, py - 2, w + 5, h + 5);
        p = edge + 2 * TILE + 2;
        stride = TILE;
    }
    light_part(t->light + y * t->line + x, t->line, p, stride, v.x & 3, v.y & 3, w, h);
    x /= 2;
    y /= 2;
    w /= 2;
    h /= 2;
    for (i = 0; i < 2; ++i) {
        const u8 *plane = i ? from->v : from->u;
        stride = from->cstride;
        p = plane + cy * stride + cx;
        if (cx < 0 || cy < 0 || cx + w + 3 > from->w / 2 || cy + h + 1 > from->h / 2) {
            patch(edge, plane, stride, from->w / 2 - 1, from->h / 2 - 1, cx, cy, w + 3, h + 1);
            p = edge;
            stride = TILE;
        }
        colour_part(t->colour[i] + y * t->colour_line + x, t->colour_line, p, stride, (u32)v.x & 7, (u32)v.y & 7, w, h);
    }
}

// ---- between the tile and the picture

APART void copy_16(u8 *to, int to_line, const u8 *from, int from_line) {
    int h;
    for (h = 16; h; --h, to += to_line, from += from_line) {
        const u32 *f = (const u32 *)from;
        u32 *t = (u32 *)to, a = f[0], b = f[1], c = f[2], d = f[3];
        t[0] = a;
        t[1] = b;
        t[2] = c;
        t[3] = d;
    }
}

APART void copy_8(u8 *to, int to_line, const u8 *from, int from_line) {
    int h;
    for (h = 8; h; --h, to += to_line, from += from_line) {
        const u32 *f = (const u32 *)from;
        u32 *t = (u32 *)to, a = f[0], b = f[1];
        t[0] = a;
        t[1] = b;
    }
}

// The tiles into the picture
APART void chip_store(Decoder *d, const Block *b);

APART void tile_store(Decoder *d, const Block *b) {
    if (d->chip) {
        chip_store(d, b);
        return;
    }
    Target t;
    target_set(&t, d, b);
    copy_16(t.light, t.line, light_tile(d), TILE);
    copy_8(t.colour[0], t.colour_line, colour_tile(d), TILE);
    copy_8(t.colour[1], t.colour_line, colour_tile(d) + 16, TILE);
    d->now->p.ids[b->y * d->w + b->x] = ++d->next_id;
    d->tile_x = b->x + 1;
}

// n: in pieces of 8 pixels
APART void copy_wide(u8 *to, const u8 *from, int stride, u32 n, int h) {
    for (; h; --h, to += stride, from += stride) {
        const u32 *f = (const u32 *)from, *end = f + 2 * n;
        u32 *t = (u32 *)to;
        for (; f != end; f += 2, t += 2) {
            u32 a = f[0], b = f[1];
            t[0] = a;
            t[1] = b;
        }
    }
}

// The same n blocks of an earlier picture, from left to right. As many as possible at once: neighbours share the lines
// of the cache
APART void blocks_same(Decoder *d, const Picture *from, u32 x, u32 y, u32 n) {
    const Picture *p = &d->now->p;
    u32 *ids = p->ids + y * d->w, *old = from->ids + y * d->w, end = x + n, at, colour_at;
    while (x < end) {
        for (n = 0; x + n < end && ids[x + n] != old[x + n]; ++n) {
            ids[x + n] = old[x + n];
        }
        if (n) {
            at = y * 16 * (u32)p->stride + x * 16;
            colour_at = y * 8 * (u32)p->cstride + x * 8;
            copy_wide(p->y + at, from->y + at, p->stride, 2 * n, 16);
            copy_wide(p->u + colour_at, from->u + colour_at, p->cstride, n, 8);
            copy_wide(p->v + colour_at, from->v + colour_at, p->cstride, n, 8);
        }
        x += n + 1;
    }
}

// The pixels around the block, from the picture into the border of the tiles
APART void chip_border_load(Decoder *d, const Block *b);

static void border_load(Decoder *d, const Block *b) {
    if (d->chip) {
        chip_border_load(d, b);
        return;
    }
    const Picture *p = &d->now->p;
    u32 x = b->x, y = b->y, k;
    int i, n, stride;
    for (k = 0; k < 3; ++k) {
        const u8 *at;
        u8 *to = k ? colour_tile(d) + 16 * (k - 1) : light_tile(d);
        n = k ? 8 : 16;
        stride = k ? p->cstride : p->stride;
        at = (k == 0 ? p->y : k == 1 ? p->u : p->v) + (y * (u32)stride + x) * (u32)n;
        if (y) {
            const u32 *from = (const u32 *)(at - stride);
            u32 *t = (u32 *)(to - TILE);
            // of the brightness also the pixels to the upper right
            for (i = 0; i < (k ? 2 : x + 1 < d->w ? 6 : 4); ++i) {
                t[i] = from[i];
            }
        }
        if (x) {
            to[-1 - TILE] = y ? at[-1 - stride] : 0;
            if (d->tile_x == x) {
                at = to + n;
                stride = TILE;
            }
            for (i = 0; i < n; ++i) {
                to[i * TILE - 1] = at[i * stride - 1];
            }
        }
    }
}

// ---- vectors (8.4.1.3)

// The 4x4 blocks of the block and around it: line 0 is above, column 0 to the left. ref: GONE when there is nothing yet
typedef struct {
    Vector v[5][6];
    i8 ref[5][6];
} Around;

#define GONE (-2)

FAST int median(int a, int b, int c) {
    int least = a < b ? a : b, most = a < b ? b : a;
    return c < least ? least : c > most ? most : c;
}

// From the vectors to the left, above, and to the upper right, and their pictures
APART Vector vector_choose(const Vector *a, const Vector *b, const Vector *c, int ra, int rb, int rc, int ref) {
    int same = (ra == ref) + (rb == ref) + (rc == ref);
    Vector v;
    if (same == 1) {
        return ra == ref ? *a : rb == ref ? *b : *c;
    }
    if (rb == GONE && rc == GONE && ra != GONE) {
        return *a;
    }
    v.x = (i16)median(a->x, b->x, c->x);
    v.y = (i16)median(a->y, b->y, c->y);
    return v;
}

// For the whole block
static Vector expected_whole(const Decoder *d, int ref) {
    const Side *left = &d->left, *up = d->above + d->b->x, *right = up + 1;
    int gone = right->ref[0] == GONE;
    return vector_choose(left->mv, up->mv, gone ? d->corner.mv + 3 : right->mv, left->ref[0], up->ref[0],
                         gone ? d->corner.ref[1] : right->ref[0], ref);
}

static void around_load(const Decoder *d, Around *a) {
    const Side *up = d->above + d->b->x;
    int i;
    memset(a->ref, GONE, sizeof a->ref);
    for (i = 0; i < 4; ++i) {
        a->v[0][i + 1] = up->mv[i];
        a->ref[0][i + 1] = up->ref[i / 2];
        a->v[i + 1][0] = d->left.mv[i];
        a->ref[i + 1][0] = d->left.ref[i / 2];
    }
    a->v[0][0] = d->corner.mv[3];
    a->ref[0][0] = d->corner.ref[1];
    a->v[0][5] = up[1].mv[0];
    a->ref[0][5] = up[1].ref[0];
}

// The vector that is expected for the part at x, y with the width w, in 4x4 blocks. shape: 1 for 16x8, 2 for 8x16
static Vector expected(const Around *a, int x, int y, int w, int ref, u32 shape) {
    const Vector *va = &a->v[y + 1][x], *vb = &a->v[y][x + 1], *vc = &a->v[y][x + w + 1];
    int ra = a->ref[y + 1][x], rb = a->ref[y][x + 1], rc = a->ref[y][x + w + 1];
    if (rc == GONE) {
        rc = a->ref[y][x];
        vc = &a->v[y][x];
    }
    if (shape == 1 && (y ? ra : rb) == ref) {
        return y ? *va : *vb;
    }
    if (shape == 2 && (x ? rc : ra) == ref) {
        return x ? *vc : *va;
    }
    return vector_choose(va, vb, vc, ra, rb, rc, ref);
}

// 9.3.3.1.1.7: one part of a vector. near: how large it was in the neighbours
APART int difference(Decoder *d, u32 context, u32 near) {
    u32 v = 0, k = 3;
    if (!yes(d, context + (near < 3 ? 0 : near > 32 ? 2 : 1))) {
        return 0;
    }
    for (v = 1; v < 9 && yes(d, context + (v < 4 ? v + 2 : 6)); ++v) {
    }
    if (v == 9) {
        while (k < 16 && even(&d->r)) {
            v += 1u << k++;
        }
        while (k--) {
            v += even(&d->r) << k;
        }
    }
    return even(&d->r) ? -(int)v : (int)v;
}

// Adds the differences to the vector that was expected. size: how large they were, for the neighbours
static Vector vector_read(Decoder *d, Vector v, const u8 *near_a, const u8 *near_b, u8 *size) {
    int dx = difference(d, 40, (u32)near_a[0] + near_b[0]), dy = difference(d, 47, (u32)near_a[1] + near_b[1]);
    v.x = (i16)(v.x + dx);
    v.y = (i16)(v.y + dy);
    dx = distance(dx);
    dy = distance(dy);
    size[0] = (u8)(dx > 100 ? 100 : dx);
    size[1] = (u8)(dy > 100 ? 100 : dy);
    return v;
}

// The vector of a part, in 4x4 blocks
APART void part_read(Decoder *d, Around *a, int x, int y, int w, int h, int ref, u32 shape) {
    Block *b = d->b;
    u8 size[2];
    Vector v = vector_read(d, expected(a, x, y, w, ref, shape), x ? d->diff[4 * y + x - 1] : d->left.diff[y],
                           y ? d->diff[4 * y + x - 4] : d->above[b->x].diff[x], size);
    int i, k;
    for (k = y; k < y + h; ++k) {
        for (i = x; i < x + w; ++i) {
            b->mv[4 * k + i] = a->v[k + 1][i + 1] = v;
            a->ref[k + 1][i + 1] = (i8)ref;
            d->diff[4 * k + i][0] = size[0];
            d->diff[4 * k + i][1] = size[1];
        }
    }
}

// 9.3.3.1.1.6
static int ref_read(Decoder *d, u32 part) {
    const Block *b = d->b;
    int a = part & 1 ? b->ref[part - 1] : d->left.ref[part >> 1];
    int c = part & 2 ? b->ref[part - 2] : d->above[b->x].ref[part & 1];
    u32 n = 0, context = (u32)(a > 0) + 2 * (c > 0);
    if (d->ref_count < 2) {
        return 0;
    }
    while (n < 32 && yes(d, 54 + context)) {
        context = n++ ? 5 : 4;
    }
    return (int)n;
}

// ---- what a block is (7.3.5)

FAST int is_intra(u32 kind) {
    return kind >= INTRA_4;
}

// 9.3.3.1.1.3. contexts: of the first question, and of the others
APART u32 intra_kind(Decoder *d, u32 first, u32 other, u32 step) {
    static const u8 SAME[4] = {2, 1, 0, 3}; // the numbering of predict_large
    Block *b = d->b;
    u32 v;
    if (!yes(d, first)) {
        return INTRA_4;
    }
    if (ends(d)) {
        return RAW;
    }
    b->cbp = yes(d, other) ? 15 : 0;
    if (yes(d, other + 1)) {
        b->cbp |= yes(d, other + 1 + step) ? 0x20 : 0x10;
    }
    v = yes(d, other + 2 + step) << 1;
    b->mode_16 = SAME[v | yes(d, other + 2 + 2 * step)];
    return INTRA_16;
}

// 9.3.3.1.1.4
APART void cbp_read(Decoder *d) {
    const Side *left = &d->left, *up = d->above + d->b->x;
    u32 a = left->cbp, c = up->cbp, i, v = 0;
    for (i = 0; i < 4; ++i) {
        u32 near_a = i & 1 ? v >> (i - 1) : a >> (i + 1), near_b = i & 2 ? v >> (i - 2) : c >> (i + 2);
        v |= yes(d, 73 + (~near_a & 1) + 2 * (~near_b & 1)) << i;
    }
    a >>= 4;
    c >>= 4;
    if (yes(d, 77 + (a != 0) + 2 * (c != 0))) {
        v |= (1 + yes(d, 81 + (a == 2) + 2 * (c == 2))) << 4;
    }
    d->b->cbp = v;
}

// 9.3.3.1.1.5
static void qp_read(Decoder *d) {
    u32 n = 0, context = d->last_delta != 0;
    while (n < 104 && yes(d, 60 + context)) {
        context = n++ ? 3 : 2;
    }
    d->last_delta = n;
    if (n) {
        d->qp = (d->qp + (n & 1 ? n / 2 + 1 : 52 - n / 2)) % 52;
    }
}

// ---- the differences of a block, from the stream into a list (7.3.5.3)

// 8.5.13.1: with a low qp the values of large blocks are rounded
APART u32 values_8_low(Decoder *d) {
    u32 plain[64], i, last, *v = d->r.to;
    for (i = 0; i < 64; ++i) {
        plain[i] = 1 << 16 | i * 2;
    }
    last = values_8(d, plain);
    for (; v != d->r.to; ++v) {
        u32 s = d->scale_8[d->qp][(*v & 255) >> 1];
        *v = (u32)(((i32)*v >> 16) * (i32)(s >> 16) + 2) >> 2 << 16 | (s & 255) | (*v & 1);
    }
    return last;
}

// The 4x4 blocks come quarter by quarter
static const u8 PLACE[16] = {0, 1, 4, 5, 2, 3, 6, 7, 8, 9, 12, 13, 10, 11, 14, 15};

// The 4x4 blocks of the quarters in cbp. near: were there values in the 4x4 blocks around them (9.3.3.1.1.9)? A bit for
// each place, with one line and one column more: 6 for the first block, 5 further for each line. The answer has the
// same bits for these blocks
FAST u32 quarters_read(Decoder *d, u32 near, u32 kind, u32 first) {
    static const u8 BIT[16] = {6, 7, 11, 12, 8, 9, 13, 14, 16, 17, 21, 22, 18, 19, 23, 24};
    const u32 *scale = d->scale_4[d->qp];
    u8 *last = d->b->last;
    u32 cbp = d->b->cbp, k, n;
    for (k = 0; k < 16; ++k) {
        u32 bit = BIT[k];
        if (!(cbp >> (k >> 2) & 1)) {
            k += 3;
            continue;
        }
        n = values_4(d, kind, scale, first, 16 - first, (near >> (bit - 1) & 1) | (near >> (bit - 5) & 1) << 1);
        last[k] = (u8)n;
        near |= (u32)(n != 0) << bit;
    }
    return near;
}

static void light_read(Decoder *d, u32 left, u32 up) {
    Block *b = d->b;
    u32 i, near;
    if (b->big) {
        for (i = 0; i < 4; ++i) {
            if (b->cbp >> i & 1) {
                b->last[4 * i] = (u8)(d->qp < 12 ? values_8_low(d) : values_8(d, d->scale_8[d->qp]));
                b->coded |= (u16)(0x33u << (i & 1) * 2 << (i >> 1) * 8);
            }
        }
        return;
    }
    near = up << 1 | (left & 1) << 5 | (left & 2) << 9 | (left & 4) << 13 | (left & 8) << 17;
    near = b->kind == INTRA_16 ? quarters_read(d, near, LIGHT_AC, 1) : quarters_read(d, near, LIGHT_4, 0);
    b->coded = (u16)((near >> 6 & 15) | (near >> 7 & 0xF0) | (near >> 8 & 0xF00) | (near >> 9 & 0xF000));
}

// 8.5.10: the first values of all 4x4 blocks came together. They lie column by column
APART void light_dc_read(Decoder *d, u32 near) {
    i16 *c = d->spread;
    u32 *list = d->r.to;
    int t[16], i, scale = (int)(d->scale_4[d->qp][0] >> 16);
    if (!values_4(d, LIGHT_DC, PLAIN, 0, 16, near)) {
        return;
    }
    d->b->dc |= 1;
    spread(c, list);
    d->r.to = list;
    for (i = 0; i < 4; ++i) {
        int a = c[4 * i] + c[4 * i + 1], b = c[4 * i] - c[4 * i + 1];
        int e = c[4 * i + 2] + c[4 * i + 3], f = c[4 * i + 2] - c[4 * i + 3];
        t[4 * i] = a + e;
        t[4 * i + 1] = a - e;
        t[4 * i + 2] = b - f;
        t[4 * i + 3] = b + f;
        c[4 * i] = c[4 * i + 1] = c[4 * i + 2] = c[4 * i + 3] = 0;
    }
    for (i = 0; i < 16; ++i) {
        int y = PLACE[i] & 3, x = PLACE[i] >> 2;
        int a = t[x] + t[x + 4], b = t[x] - t[x + 4], e = t[x + 8] + t[x + 12], f = t[x + 8] - t[x + 12];
        int v = y == 0 ? a + e : y == 1 ? a - e : y == 2 ? b - f : b + f;
        d->b->first[i] = (i16)((v * scale + 2) >> 2);
    }
}

static void colour_read(Decoder *d) {
    Block *b = d->b;
    const Side *left = &d->left, *up = d->above + b->x;
    u32 outside = is_intra(b->kind), i, k, coded = 0;
    u32 left_dc = left->kind == NONE ? outside * 7 : left->dc, up_dc = up->kind == NONE ? outside * 7 : up->dc;
    u32 left_ac = left->kind == NONE ? outside * 15 : left->colour_coded;
    u32 up_ac = up->kind == NONE ? outside * 15 : up->colour_coded;
    for (i = 0; i < 2; ++i) {
        i16 *c = d->spread, *to = b->first + 16 + 4 * i;
        u32 *list = d->r.to;
        int s = (int)(d->scale_4[d->colour_qps[i][d->qp]][0] >> 16), p, q, m, n;
        if (values_4(d, COLOUR_DC, PLAIN, 0, 4, (left_dc >> (i + 1) & 1) + 2 * (up_dc >> (i + 1) & 1))) {
            b->dc |= 2u << i;
            // the places of the first four values in ORDER_4
            spread(c, list);
            d->r.to = list;
            // 8.5.11
            p = c[0] + c[4];
            q = c[0] - c[4];
            m = c[1] + c[2];
            n = c[1] - c[2];
            c[0] = c[4] = c[1] = c[2] = 0;
            to[0] = (i16)((p + m) * s >> 1);
            to[1] = (i16)((q + n) * s >> 1);
            to[2] = (i16)((p - m) * s >> 1);
            to[3] = (i16)((q - n) * s >> 1);
        }
    }
    if (!(b->cbp & 0x20)) {
        return;
    }
    for (i = 0; i < 2; ++i) {
        u32 mine = 0, a = left_ac >> 2 * i, c = up_ac >> 2 * i;
        for (k = 0; k < 4; ++k) {
            u32 near_a = k & 1 ? mine >> (k - 1) : a >> (k >> 1), near_b = k & 2 ? mine >> (k - 2) : c >> (k & 1);
            u32 last =
                values_4(d, COLOUR_AC, d->scale_4[d->colour_qps[i][d->qp]], 1, 15, (near_a & 1) + 2 * (near_b & 1));
            if (last) {
                b->last[16 + 4 * i + k] = (u8)last;
                mine |= 1u << k;
            }
        }
        coded |= mine << 4 * i;
    }
    b->colour_coded = coded;
}

APART void values_all(Decoder *d) {
    Block *b = d->b;
    const Side *left = &d->left, *up = d->above + b->x;
    u32 outside = is_intra(b->kind) ? 15 : 0;
    if (b->kind == INTRA_16) {
        light_dc_read(d, (left->kind == NONE ? 1 : left->dc & 1) + 2 * (up->kind == NONE ? 1u : up->dc & 1u));
    }
    if (b->cbp & 15) {
        light_read(d, left->kind == NONE ? outside : left->coded, up->kind == NONE ? outside : up->coded);
    }
    if (b->cbp >> 4) {
        colour_read(d);
    }
}

// ---- values onto the tile

FAST const u32 *add_small(Decoder *d, u32 last, int first, const u32 *v, u8 *to) {
    if (last > 1) {
        d->spread[0] = (i16)first;
        v = spread(d->spread, v);
        add_4(to, d->spread);
    } else {
        first = last ? (i32)*v++ >> 16 : first;
        if ((u32)(first + 32) > 63) {
            add_dc(to, first);
        }
    }
    return v;
}

static const u32 *add_large(Decoder *d, const Block *b, const u32 *v, u8 *to, u32 i) {
    u32 last = b->last[i];
    if (last == 1) {
        int first = (i32)*v >> 16;
        if ((u32)(first + 32) > 63) {
            add_dc(to, first);
            add_dc(to + 4, first);
            add_dc(to + 4 * TILE, first);
            add_dc(to + 4 * TILE + 4, first);
        }
        return v + 1;
    }
    v = spread(d->spread, v);
    if (last > 10) {
        add_8_all(to, d->spread);
    } else {
        add_8_few(to, d->spread);
    }
    return v;
}

FAST int place_x(u32 i) {
    return (int)((i & 1) * 4 + (i >> 2 & 1) * 8);
}

FAST int place_y(u32 i) {
    return (int)((i >> 1 & 1) * 4 + (i >> 3) * 8);
}

// Where the 4x4 blocks are in the tile
#define AT(x, y) ((y) * 4 * TILE + (x) * 4)
static const u16 PIXEL[16] = {AT(0, 0), AT(1, 0), AT(0, 1), AT(1, 1), AT(2, 0), AT(3, 0), AT(2, 1), AT(3, 1),
                              AT(0, 2), AT(1, 2), AT(0, 3), AT(1, 3), AT(2, 2), AT(3, 2), AT(2, 3), AT(3, 3)};

// The answer of both is where the values go on
APART const u32 *light_add(Decoder *d, const Block *b) {
    u8 *to = light_tile(d);
    const u32 *v = b->values;
    u32 i, k, apart = b->kind == INTRA_16;
    for (i = 0; i < 16; i += 4) {
        if (b->big) {
            if (b->cbp >> (i >> 2) & 1) {
                v = add_large(d, b, v, to + PIXEL[i], i);
            }
        } else if (apart || *(const u32 *)(b->last + i)) {
            for (k = i; k < i + 4; ++k) {
                v = add_small(d, b->last[k], apart ? b->first[k] : 0, v, to + PIXEL[k]);
            }
        }
    }
    return v;
}

APART void colour_add(Decoder *d, const Block *b, const u32 *v) {
    u32 i, k;
    for (i = 0; i < 2; ++i) {
        const u8 *last = b->last + 16 + 4 * i;
        u8 *to = colour_tile(d) + 16 * i;
        u32 apart = b->dc >> (1 + i) & 1;
        for (k = 0; (apart || *(const u32 *)last) && k < 4; ++k) {
            v = add_small(d, last[k], apart ? b->first[16 + 4 * i + k] : 0, v, to + (k & 1) * 4 + (k >> 1) * 4 * TILE);
        }
    }
}

// ---- a block that is predicted from its neighbours

// May its pixels be used?
static int usable(const Decoder *d, u32 kind) {
    return kind != NONE && (!d->constrained || is_intra(kind));
}

// 8.3.1.1: the way each small block is predicted
APART void modes_read(Decoder *d) {
    Block *b = d->b;
    u32 i, k, at, step = b->big ? 4 : 1;
    int a, c, v;
    for (i = 0; i < 16; i += step) {
        at = PLACE[i];
        a = at & 3 ? b->mode[at - 1] : d->left.mode[at >> 2];
        c = at >> 2 ? b->mode[at - 4] : d->above[b->x].mode[at];
        v = a < c ? a : c;
        v = v < 0 ? 2 : v;
        if (!yes(d, 68)) {
            int m = (int)yes(d, 69);
            m |= (int)yes(d, 69) << 1;
            m |= (int)yes(d, 69) << 2;
            v = m + (m >= v);
        }
        for (k = 0; k < step; ++k) {
            b->mode[PLACE[i + k]] = (i8)v;
        }
    }
}

// Which neighbours an 8x8 block, or a 4x4 block (small), at i has. Bit 0: left, 1: above, 2: the corner, 3: upper right
FAST u32 neighbours(const Block *b, u32 i, int small) {
    // for which 4x4 blocks the one to the upper right is there already. Bit: its number line by line
    const u32 have = 0x5750u;
    u32 x = (u32)place_x(i), y = (u32)place_y(i), v = (x || b->left) | (y || b->top) << 1;
    v |= (x && y ? 1u : x ? b->top : y ? b->left : b->corner) << 2;
    if (small) {
        return v | (y ? have >> (y + x / 4) & 1 : x < 12 ? b->top : b->right) << 3;
    }
    return v | (i == 0 ? b->top : i == 4 ? b->right : i == 8) << 3;
}

// Do they allow this way of prediction? Of the standard, 8.3.1.2: some need neighbours that may be missing
static int allowed(u32 near, int mode) {
    static const u8 NEEDS[9] = {2, 1, 0, 2, 7, 7, 7, 2, 1};
    return (near & NEEDS[mode]) == NEEDS[mode];
}

static int modes_allowed(const Block *b) {
    static const u8 NEEDS[4] = {0, 1, 2, 7}; // for predict_large
    u32 near = b->left | b->top << 1 | b->corner << 2, i;
    if ((near & NEEDS[b->colour_mode]) != NEEDS[b->colour_mode]) {
        return 0;
    }
    if (b->kind == INTRA_16) {
        return (near & NEEDS[b->mode_16]) == NEEDS[b->mode_16];
    }
    // inside the block all of them are there
    if (near == 7) {
        return 1;
    }
    for (i = 0; i < 16; i += b->big ? 4 : 1) {
        if (!allowed(neighbours(b, i, !b->big), b->mode[PLACE[i]])) {
            return 0;
        }
    }
    return 1;
}

APART void intra_make(Decoder *d, Block *b) {
    u8 *to = light_tile(d);
    const u32 *v = b->values;
    u32 i, near;
    border_load(d, b);
    if (b->kind == INTRA_16) {
        predict_large(to, 16, b->mode_16, b->left, b->top);
        if (b->cbp & 15 || b->dc & 1) {
            v = light_add(d, b);
        }
    } else {
        for (i = 0; i < 16; i += b->big ? 4 : 1) {
            u8 *p = to + PIXEL[i];
            near = neighbours(b, i, !b->big);
            predict_small(p, b->big ? 8 : 4, b->mode[PLACE[i]], near & 1, near >> 1 & 1, near >> 2 & 1, near >> 3);
            if (!b->cbp) {
                continue;
            }
            if (!b->big) {
                v = add_small(d, b->last[i], b->kind == INTRA_16 ? b->first[i] : 0, v, p);
            } else if (b->cbp >> (i >> 2) & 1) {
                v = add_large(d, b, v, p, i);
            }
        }
    }
    predict_large(colour_tile(d), 8, b->colour_mode, b->left, b->top);
    predict_large(colour_tile(d) + 16, 8, b->colour_mode, b->left, b->top);
    if (b->cbp >> 4) {
        colour_add(d, b, v);
    }
    tile_store(d, b);
}

// 7.3.5: pixels without any compression
APART int raw_read(Decoder *d) {
    Reader *r = &d->r;
    const u8 *at = r->at;
    u8 *to = (u8 *)d->r.to;
    int i, back = r->count >> 3;
    // the reader is ahead
    while (back-- > 0) {
        --at;
        if (at[0] == 3 && !at[-1] && !at[-2]) {
            --at;
        }
    }
    for (i = 0; i < 384; ++i) {
        if (at < r->end && at[0] == 3 && !at[-1] && !at[-2]) {
            ++at;
        }
        if (at >= r->end) {
            return -1;
        }
        to[i] = *at++;
    }
    d->r.to += 384 / 4;
    reader_start(r, at, r->end);
    return 0;
}

APART void raw_make(Decoder *d, Block *b) {
    const u8 *from = (const u8 *)b->values;
    copy_16(light_tile(d), TILE, from, 16);
    copy_8(colour_tile(d), TILE, from + 256, 8);
    copy_8(colour_tile(d) + 16, TILE, from + 320, 8);
    tile_store(d, b);
}

// ---- how the edges around the 4x4 blocks are smoothed (8.7.2.1)

// Do two 4x4 blocks come from different places?
FAST u32 far_apart(const Vector *a, const Vector *b, u32 frame_a, u32 frame_b) {
    if (frame_a != frame_b) {
        return 1;
    }
    return *(const u32 *)a != *(const u32 *)b && ((u32)(a->x - b->x + 3) > 6 || (u32)(a->y - b->y + 3) > 6);
}

APART void edges_set(Decoder *d) {
    Block *b = d->b;
    Edges *e = d->edges + (b->y & (ROWS - 1)) * d->w + b->x;
    const Side *left = &d->left, *up = d->above + b->x;
    u32 i, k, n, coded = b->coded, across, down, frame[4];
    e->qp = (u8)(b->kind == RAW ? 0 : d->qp);
    e->left_qp = left->qp;
    e->up_qp = up->qp;
    e->kind = (u8)(is_intra(b->kind) ? 3 : 2);
    e->left_kind = (u8)(left->kind == NONE ? 0 : is_intra(b->kind) || is_intra(left->kind) ? 4 : 2);
    e->up_kind = (u8)(up->kind == NONE ? 0 : is_intra(b->kind) || is_intra(up->kind) ? 4 : 2);
    e->across_far = e->down_far = 0;
    if (e->qp < d->quiet && e->left_qp < d->quiet && e->up_qp < d->quiet) {
        e->across = e->down = e->left_kind = e->up_kind = 0;
        return;
    }
    if (is_intra(b->kind)) {
        e->across = b->big ? 0x5555 : 0xFFFF;
        e->down = b->big ? 0x0F0F : 0xFFFF;
        return;
    }
    // where there are values on one of the two sides
    n = left->coded;
    e->across = (u16)(coded | (coded << 1 & 0xEEEE) | (n & 1) | (n & 2) << 3 | (n & 4) << 6 | (n & 8) << 9);
    e->down = (u16)(coded | coded << 4 | up->coded);
    if (!b->shape && left->even && up->even) {
        frame[0] = (u32)(d->refs[b->ref[0]] - d->frames);
        e->across_far = (u16)(far_apart(b->mv, left->mv, frame[0], left->frame[0]) * 0x1111);
        e->down_far = (u16)(far_apart(b->mv, up->mv, frame[0], up->frame[0]) * 0x000F);
        if (b->big) {
            e->across &= 0x5555;
            e->across_far &= 0x5555;
            e->down &= 0x0F0F;
        }
        return;
    }
    for (i = 0; i < 4; ++i) {
        frame[i] = (u32)(d->refs[b->ref[i]] - d->frames);
    }
    across = down = 0;
    for (i = 0; i < 4; ++i) {
        across |= far_apart(b->mv + (b->shape ? 4 * i : 0), left->mv + i, frame[i & 2], left->frame[i >> 1]) << 4 * i;
        down |= far_apart(b->mv + (b->shape ? i : 0), up->mv + i, frame[i >> 1], up->frame[i >> 1]) << i;
    }
    if (b->shape == 1) {
        down |= far_apart(b->mv + 0, b->mv + 8, frame[0], frame[2]) * 0x0F00;
    } else if (b->shape == 2) {
        across |= far_apart(b->mv + 0, b->mv + 2, frame[0], frame[1]) * 0x4444;
    } else if (b->shape == 3) {
        for (n = 0; n < 16; ++n) {
            i = n >> 2;
            k = n & 3;
            if (k) {
                across |=
                    far_apart(b->mv + n, b->mv + n - 1, frame[(i & 2) + (k >> 1)], frame[(i & 2) + ((k - 1) >> 1)])
                    << n;
            }
            if (i) {
                down |= far_apart(b->mv + n, b->mv + n - 4, frame[(i & 2) + (k >> 1)], frame[((i - 1) & 2) + (k >> 1)])
                        << n;
            }
        }
    }
    e->across_far = (u16)across;
    e->down_far = (u16)down;
    if (b->big) {
        e->across &= 0x5555;
        e->across_far &= 0x5555;
        e->down &= 0x0F0F;
        e->down_far &= 0x0F0F;
    }
}

// Is the difference below b? less: b - 1, twice: 2 * b - 1
#define NEAR(difference, less, twice) ((u32)((difference) + (less)) < (u32)(twice))

// 8.7.2.3, for one line. across: from one side of the edge to the other. Did it change?
FAST int smooth_weak(u8 *p, int across, int a, int a2, int b, int b2, int most, int light) {
    int p0 = p[-across], q0 = p[0], p1, q1, v = q0 - p0, t, w, changed = 0;
    if (!NEAR(v, a, a2)) {
        return 0;
    }
    p1 = p[-2 * across];
    if (!NEAR(p1 - p0, b, b2)) {
        return 0;
    }
    q1 = p[across];
    if (!NEAR(q1 - q0, b, b2)) {
        return 0;
    }
    t = most + !light;
    if (light) {
        int p2 = p[-3 * across], q2 = p[2 * across], half = (p0 + q0 + 1) >> 1;
        if (NEAR(p2 - p0, b, b2)) {
            w = limit(((p2 + half) >> 1) - p1, -most, most);
            p[-2 * across] = (u8)(p1 + w);
            changed = w;
            ++t;
        }
        if (NEAR(q2 - q0, b, b2)) {
            w = limit(((q2 + half) >> 1) - q1, -most, most);
            p[across] = (u8)(q1 + w);
            changed |= w;
            ++t;
        }
    }
    v = limit((v * 4 + p1 - q1 + 4) >> 3, -t, t);
    if (!v) {
        return changed;
    }
    p0 += v;
    q0 -= v;
    if (__builtin_expect(((p0 | q0) & ~255) != 0, 0)) {
        p0 = clip(p0);
        q0 = clip(q0);
    }
    p[-across] = (u8)p0;
    p[0] = (u8)q0;
    return 1;
}

// 8.7.2.4: the edge of a block that is predicted from its neighbours, for n lines
FAST int smooth_strong(u8 *p, int across, int along, int n, const Strength *s, int light) {
    int a = s->a - 1, a2 = 2 * s->a - 1, b = s->b - 1, b2 = 2 * s->b - 1, small = (s->a >> 2) + 1, changed = 0;
    for (; n; --n, p += along) {
        int p0 = p[-across], q0 = p[0], p1, q1, p2, q2, t, sum, close;
        if (!NEAR(p0 - q0, a, a2)) {
            continue;
        }
        p1 = p[-2 * across];
        q1 = p[across];
        if (!NEAR(p1 - p0, b, b2) || !NEAR(q1 - q0, b, b2)) {
            continue;
        }
        changed = 1;
        sum = p0 + q0;
        close = light && NEAR(p0 - q0, small, 2 * small + 1);
        if (close && (p2 = p[-3 * across], NEAR(p2 - p0, b, b2))) {
            t = p2 + p1 + sum;
            p[-across] = (u8)((t + p1 + sum + q1 + 4) >> 3);
            p[-2 * across] = (u8)((t + 2) >> 2);
            p[-3 * across] = (u8)((2 * (p[-4 * across] + p2) + t + 4) >> 3);
        } else {
            p[-across] = (u8)((2 * p1 + p0 + q1 + 2) >> 2);
        }
        if (close && (q2 = p[2 * across], NEAR(q2 - q0, b, b2))) {
            t = sum + q1 + q2;
            p[0] = (u8)((t + p1 + sum + q1 + 4) >> 3);
            p[across] = (u8)((t + 2) >> 2);
            p[2 * across] = (u8)((2 * (p[3 * across] + q2) + t + 4) >> 3);
        } else {
            p[0] = (u8)((2 * q1 + q0 + p1 + 2) >> 2);
        }
    }
    return changed;
}

APART int strong_left(u8 *p, int stride, const Strength *s) {
    return smooth_strong(p, 1, stride, 16, s, 1);
}

APART int strong_up(u8 *p, int stride, const Strength *s) {
    return smooth_strong(p, stride, 1, 16, s, 1);
}

APART int strong_colour(u8 *p, int across, int along, const Strength *s) {
    return smooth_strong(p, across, along, 8, s, 0);
}

// The strengths of four pieces of an edge, a byte each. coded, far: a bit for each, step bits apart
FAST u32 strengths_of(u32 kind, u32 coded, u32 far, int step) {
    u32 c = (coded & 1) | (coded >> step & 1) << 8 | (coded >> 2 * step & 1) << 16 | (coded >> 3 * step & 1) << 24;
    u32 f = (far & 1) | (far >> step & 1) << 8 | (far >> 2 * step & 1) << 16 | (far >> 3 * step & 1) << 24;
    return c * kind | (f & ~c);
}

// One edge of the brightness: four times four lines
FAST int light_edge(u8 *p, int stride, u32 strengths, const Strength *s, int down) {
    int a = s->a - 1, a2 = 2 * s->a - 1, b = s->b - 1, b2 = 2 * s->b - 1, changed = 0, i;
    int across = down ? stride : 1, along = down ? 1 : stride;
    for (; strengths; strengths >>= 8, p += 4 * along) {
        u8 *q = p;
        int most;
        if (!(strengths & 255)) {
            continue;
        }
        if (down) {
            // nothing to do where all lines are the same
            const u32 *w = (const u32 *)(p - across), *v = (const u32 *)p;
            if (*w == *v && *(const u32 *)(p + across) == *v && *(const u32 *)(p - 2 * across) == *v &&
                *(const u32 *)(p + 2 * across) == *v && *(const u32 *)(p - 3 * across) == *v) {
                continue;
            }
        }
        most = s->most[(strengths & 255) - 1];
        for (i = 4; i; --i, q += along) {
            if (!down) {
                u32 z = *(const u32 *)q;
                if (z == *(const u32 *)(q - 4) && z == (z >> 8 | z << 24)) {
                    continue;
                }
            }
            changed |= smooth_weak(q, across, a, a2, b, b2, most, 1);
        }
    }
    return changed;
}

APART int light_left(u8 *p, int stride, u32 strengths, const Strength *s) {
    return light_edge(p, stride, strengths, s, 0);
}

APART int light_up(u8 *p, int stride, u32 strengths, const Strength *s) {
    return light_edge(p, stride, strengths, s, 1);
}

// One edge of a colour: four times two lines
FAST int colour_edge(u8 *p, int stride, u32 strengths, const Strength *s, int down) {
    int a = s->a - 1, a2 = 2 * s->a - 1, b = s->b - 1, b2 = 2 * s->b - 1, changed = 0;
    int across = down ? stride : 1, along = down ? 1 : stride;
    for (; strengths; strengths >>= 8, p += 2 * along) {
        int most;
        if (!(strengths & 255)) {
            continue;
        }
        // nothing to do where all pixels are the same
        if (down) {
            u32 z = *(const u16 *)p;
            if (z == *(const u16 *)(p - across) && z == *(const u16 *)(p + across) &&
                z == *(const u16 *)(p - 2 * across)) {
                continue;
            }
        }
        most = s->most[(strengths & 255) - 1];
        changed |= smooth_weak(p, across, a, a2, b, b2, most, 0);
        changed |= smooth_weak(p + along, across, a, a2, b, b2, most, 0);
    }
    return changed;
}

APART int colour_left(u8 *p, int stride, u32 strengths, const Strength *s) {
    return colour_edge(p, stride, strengths, s, 0);
}

APART int colour_up(u8 *p, int stride, u32 strengths, const Strength *s) {
    return colour_edge(p, stride, strengths, s, 1);
}

// All edges of a block in one direction. Bit 0: the block changed, bit 1: the one before it changed
FAST u32 smooth_block(const Decoder *d, const Edges *e, u8 *const *planes, int down) {
    const Picture *f = &d->now->p;
    u32 coded = down ? e->down : e->across, far = down ? e->down_far : e->across_far, i, k, changed = 0;
    u32 before = down ? e->up_kind : e->left_kind, qp = e->qp, near = down ? e->up_qp : e->left_qp, strengths, q;
    const u32 first = down ? 0x000F : 0x1111, step = down ? 4 : 1;
    int line = f->stride, colour_line = f->cstride;
    const Strength *s;
    if (before == 4) {
        s = d->strengths + ((qp + near + 1) >> 1);
        if (s->a && (down ? strong_up(planes[0], line, s) : strong_left(planes[0], line, s))) {
            changed = 3;
        }
        for (k = 0; k < 2; ++k) {
            s = d->strengths + ((d->colour_qps[k][qp] + d->colour_qps[k][near] + 1) >> 1);
            if (s->a && strong_colour(planes[1 + k], down ? colour_line : 1, down ? 1 : colour_line, s)) {
                changed = 3;
            }
        }
    }
    if (before == 4 || !before) {
        coded &= ~first;
        far &= ~first;
    }
    for (i = 0; i < 4 && (coded | far); ++i, coded >>= step, far >>= step) {
        if (!((coded | far) & first)) {
            continue;
        }
        strengths = strengths_of(i ? e->kind : before, coded, far, down ? 1 : 4);
        s = d->strengths + (i ? qp : (qp + near + 1) >> 1);
        if (s->a && (down ? light_up(planes[0] + 4 * (int)i * line, line, strengths, s)
                          : light_left(planes[0] + 4 * i, line, strengths, s))) {
            changed |= i ? 1 : 3;
        }
        for (k = 0; !(i & 1) && k < 2; ++k) {
            q = d->colour_qps[k][qp];
            s = d->strengths + (i ? q : (q + d->colour_qps[k][near] + 1) >> 1);
            if (s->a && (down ? colour_up(planes[1 + k] + 2 * (int)i * colour_line, colour_line, strengths, s)
                              : colour_left(planes[1 + k] + 2 * i, colour_line, strengths, s))) {
                changed |= i ? 1 : 3;
            }
        }
    }
    return changed;
}

APART void smooth_row(Decoder *d, u32 y) {
    const Picture *f = &d->now->p;
    const Edges *e = d->edges + (y & (ROWS - 1)) * d->w;
    u32 x, c, *id = f->ids + y * d->w;
    u8 *planes[3];
    planes[0] = f->y + y * 16 * (u32)f->stride;
    planes[1] = f->u + y * 8 * (u32)f->cstride;
    planes[2] = f->v + y * 8 * (u32)f->cstride;
    for (x = 0; x < d->w; ++x, ++e, ++id, planes[0] += 16, planes[1] += 8, planes[2] += 8) {
        if (!(e->across | e->down | e->across_far | e->down_far) && e->left_kind != 4 && e->up_kind != 4) {
            continue;
        }
        c = smooth_block(d, e, planes, 0);
        if (c & 2) {
            id[-1] = ++d->next_id;
        }
        c |= smooth_block(d, e, planes, 1) << 2;
        if (c & 8) {
            *(id - d->w) = ++d->next_id;
        }
        if (c) {
            *id = ++d->next_id;
        }
    }
}

// ---- one block

FAST void four_set(void *to, u32 v) {
    *(u32 *)to = v;
}

// What the blocks to the right and below will want to know
APART void sides_set(Decoder *d) {
    const Block *b = d->b;
    Side *up = d->above + b->x, *left = &d->left;
    u32 i, raw = b->kind == RAW, c = b->coded, k = b->colour_coded;
    d->corner.kind = up->kind;
    d->corner.ref[1] = up->ref[1];
    d->corner.mv[3] = up->mv[3];
    left->kind = up->kind = (u8)b->kind;
    left->big = up->big = (u8)b->big;
    left->qp = up->qp = (u8)(raw ? 0 : d->qp);
    if (raw) {
        left->cbp = up->cbp = 0x2F;
        left->dc = up->dc = 7;
        left->coded = up->coded = left->colour_coded = up->colour_coded = 15;
    } else {
        left->cbp = up->cbp = (u8)b->cbp;
        left->dc = up->dc = (u8)b->dc;
        left->coded = (u8)((c >> 3 & 1) | (c >> 6 & 2) | (c >> 9 & 4) | (c >> 12 & 8));
        up->coded = (u8)(c >> 12);
        left->colour_coded = (u8)((k >> 1 & 1) | (k >> 2 & 2) | (k >> 3 & 4) | (k >> 4 & 8));
        up->colour_coded = (u8)((k >> 2 & 3) | (k >> 4 & 12));
    }
    if (is_intra(b->kind)) {
        left->colour_mode = up->colour_mode = (u8)b->colour_mode;
        left->even = up->even = 1;
        for (i = 0; i < 2; ++i) {
            left->ref[i] = up->ref[i] = -1;
            left->frame[i] = up->frame[i] = 255;
            four_set(left->diff[2 * i], 0);
            four_set(up->diff[2 * i], 0);
        }
        for (i = 0; i < 4; ++i) {
            four_set(left->mv + i, 0);
            four_set(up->mv + i, 0);
        }
        if (b->kind == INTRA_4 || b->kind == INTRA_8) {
            for (i = 0; i < 4; ++i) {
                left->mode[i] = b->mode[4 * i + 3];
                up->mode[i] = b->mode[12 + i];
            }
            return;
        }
        four_set(left->mode, 0x02020202u);
        four_set(up->mode, 0x02020202u);
        return;
    }
    left->colour_mode = up->colour_mode = 0;
    left->even = up->even = !b->shape;
    if (!b->shape) {
        left->ref[0] = left->ref[1] = b->ref[0];
        left->frame[0] = left->frame[1] = (u8)(d->refs[b->ref[0]] - d->frames);
        four_set(left->mode, d->constrained ? 0xFFFFFFFFu : 0x02020202u);
        *(u16 *)left->diff[0] = *(u16 *)left->diff[1] = *(u16 *)left->diff[2] = *(u16 *)left->diff[3] =
            *(const u16 *)d->diff[0];
        left->mv[0] = left->mv[1] = left->mv[2] = left->mv[3] = b->mv[0];
        *(u16 *)up->ref = *(const u16 *)left->ref;
        *(u16 *)up->frame = *(const u16 *)left->frame;
        four_set(up->mode, *(const u32 *)left->mode);
        four_set(up->diff[0], *(const u32 *)left->diff[0]);
        four_set(up->diff[2], *(const u32 *)left->diff[2]);
        up->mv[0] = up->mv[1] = up->mv[2] = up->mv[3] = b->mv[0];
        return;
    }
    four_set(left->mode, d->constrained ? 0xFFFFFFFFu : 0x02020202u);
    four_set(up->mode, d->constrained ? 0xFFFFFFFFu : 0x02020202u);
    for (i = 0; i < 2; ++i) {
        left->ref[i] = b->ref[2 * i + 1];
        up->ref[i] = b->ref[2 + i];
        left->frame[i] = (u8)(d->refs[left->ref[i]] - d->frames);
        up->frame[i] = (u8)(d->refs[up->ref[i]] - d->frames);
    }
    for (i = 0; i < 4; ++i) {
        u32 l = 4 * i + 3, u = 12 + i;
        left->mv[i] = b->mv[l];
        up->mv[i] = b->mv[u];
        *(u16 *)left->diff[i] = *(const u16 *)d->diff[l];
        *(u16 *)up->diff[i] = *(const u16 *)d->diff[u];
    }
}

static int ref_good(const Decoder *d, int ref) {
    return ref >= 0 && (u32)ref < d->ref_count && d->refs[ref];
}

APART int skipped_read(Decoder *d) {
    Block *b = d->b;
    const Side *left = &d->left, *up = d->above + b->x;
    Vector v = {0, 0};
    b->kind = SKIPPED;
    four_set(b->ref, 0);
    *(u16 *)d->diff[0] = 0;
    if (!ref_good(d, 0)) {
        return -1;
    }
    // 8.4.1.1
    if (left->kind != NONE && up->kind != NONE && (left->ref[0] || left->mv[0].x || left->mv[0].y) &&
        (up->ref[0] || up->mv[0].x || up->mv[0].y)) {
        v = expected_whole(d, 0);
    }
    b->mv[0] = v;
    return 0;
}

APART int inter_read(Decoder *d) {
    // shape: 16x16, 16x8, 8x16, 8x8. sub, for each quarter: 8x8, 8x4, 4x8, 4x4
    Block *b = d->b;
    Around a;
    u32 shape, i, k, any = 0;
    if (yes(d, 15)) {
        shape = yes(d, 17) ? 1 : 2;
    } else {
        shape = yes(d, 16) ? 3 : 0;
    }
    b->shape = shape;
    four_set(b->sub, 0);
    if (shape == 3) {
        for (i = 0; i < 4; ++i) {
            if (!yes(d, 21)) {
                b->sub[i] = (u8)(!yes(d, 22) ? 1 : yes(d, 23) ? 2 : 3);
                any = 1;
            }
        }
    }
    if (shape == 0) {
        i = (u32)ref_read(d, 0);
        if (!ref_good(d, (int)i)) {
            return -1;
        }
        four_set(b->ref, i * 0x01010101u);
        b->mv[0] = vector_read(d, expected_whole(d, (int)i), d->left.diff[0], d->above[b->x].diff[0], d->diff[0]);
    } else {
        for (i = 0; i < 4; ++i) {
            // the quarters that share one part take its number
            if (shape == 1 && i & 1) {
                b->ref[i] = b->ref[i - 1];
            } else if (shape == 2 && i > 1) {
                b->ref[i] = b->ref[i - 2];
            } else {
                b->ref[i] = (i8)ref_read(d, i);
            }
            if (!ref_good(d, b->ref[i])) {
                return -1;
            }
        }
        around_load(d, &a);
        if (shape == 1) {
            part_read(d, &a, 0, 0, 4, 2, b->ref[0], 1);
            part_read(d, &a, 0, 2, 4, 2, b->ref[2], 1);
        } else if (shape == 2) {
            part_read(d, &a, 0, 0, 2, 4, b->ref[0], 2);
            part_read(d, &a, 2, 0, 2, 4, b->ref[1], 2);
        }
        for (i = 0; shape == 3 && i < 4; ++i) {
            int x = (int)(i & 1) * 2, y = (int)(i >> 1) * 2, w = b->sub[i] > 1 ? 1 : 2, h = b->sub[i] & 1 ? 1 : 2;
            for (k = 0; k < 4; ++k) {
                if (!((k & 1 && w == 2) || (k & 2 && h == 2))) {
                    part_read(d, &a, x + (int)(k & 1), y + (int)(k >> 1), w, h, b->ref[i], 0);
                }
            }
        }
    }
    cbp_read(d);
    if (b->cbp & 15 && d->big_allowed && !any) {
        b->big = yes(d, 399 + d->left.big + d->above[b->x].big);
    }
    return 0;
}

APART void inter_make(Decoder *d, Block *b) {
    u32 shape = b->shape, i, k;
    const u32 *v = b->values;
    Target t;
    int light_tiled, colour_tiled = b->cbp >> 4 != 0;
    target_set(&t, d, b);
    d->tile_x = 0;
    light_tiled = b->cbp & 15 || shape || mixes(b->mv[0]);
    if (light_tiled) {
        t.light = light_tile(d);
        t.line = TILE;
    }
    if (colour_tiled) {
        t.colour[0] = colour_tile(d);
        t.colour[1] = colour_tile(d) + 16;
        t.colour_line = TILE;
    }
    if (!shape) {
        part(b, &t, &d->refs[b->ref[0]]->p, b->mv[0], 0, 0, 16, 16);
    }
    for (i = 0; shape && i < 4; ++i) {
        const Picture *from = &d->refs[b->ref[i]]->p;
        int x = (int)(i & 1) * 8, y = (int)(i >> 1) * 8, w = shape == 1 ? 16 : 8, h = shape == 2 ? 16 : 8;
        u32 sub = b->sub[i];
        if ((x && w == 16) || (y && h == 16)) {
            continue;
        }
        w = sub > 1 ? 4 : w;
        h = sub & 1 ? 4 : h;
        for (k = 0; k < (sub ? 4u : 1u); ++k) {
            int px = x + (int)(k & 1) * 4, py = y + (int)(k >> 1) * 4;
            if (!((k & 1 && w == 8) || (k & 2 && h == 8))) {
                part(b, &t, from, b->mv[py + px / 4], px, py, w, h);
            }
        }
    }
    if (b->cbp & 15) {
        v = light_add(d, b);
    }
    if (colour_tiled) {
        colour_add(d, b, v);
    }
    target_set(&t, d, b);
    if (light_tiled) {
        copy_16(t.light, t.line, light_tile(d), TILE);
    }
    if (colour_tiled) {
        copy_8(t.colour[0], t.colour_line, colour_tile(d), TILE);
        copy_8(t.colour[1], t.colour_line, colour_tile(d) + 16, TILE);
    }
    d->now->p.ids[b->y * d->w + b->x] = ++d->next_id;
}

// 0: go on, below 0: the stream is damaged
APART void chip_values_read(Decoder *d);

static int block_read(Decoder *d) {
    Block *b = d->b;
    const Side *left = &d->left, *up = d->above + b->x;
    u32 k;
    b->cbp = b->big = b->dc = b->coded = b->colour_coded = b->colour_mode = b->shape = 0;
    b->values = d->r.to;
    if (!d->intra_only) {
        if (yes(d, 11 + (left->kind > SKIPPED) + (up->kind > SKIPPED))) {
            d->last_delta = 0;
            return skipped_read(d);
        }
        if (!yes(d, 14)) {
            b->kind = INTER;
            if (inter_read(d)) {
                return -1;
            }
        } else {
            b->kind = intra_kind(d, 17, 18, 0);
        }
    } else {
        k = (left->kind != NONE && left->kind != INTRA_4 && left->kind != INTRA_8) +
            (up->kind != NONE && up->kind != INTRA_4 && up->kind != INTRA_8);
        b->kind = intra_kind(d, 3 + k, 6, 1);
    }
    if (b->kind == RAW) {
        d->last_delta = 0;
        return raw_read(d);
    }
    if (is_intra(b->kind)) {
        if (b->kind == INTRA_4) {
            if (d->big_allowed && yes(d, 399 + left->big + up->big)) {
                b->kind = INTRA_8;
                b->big = 1;
            }
            modes_read(d);
        }
        // 9.3.3.1.1.8
        if (yes(d, 64 + (left->colour_mode != 0) + (up->colour_mode != 0))) {
            b->colour_mode = !yes(d, 67) ? 1 : !yes(d, 67) ? 2 : 3;
        }
        if (b->kind != INTRA_16) {
            cbp_read(d);
        }
    }
    if (b->cbp || b->kind == INTRA_16) {
        qp_read(d);
        if (d->chip && b->kind == INTER) {
            chip_values_read(d);
            return 0;
        }
        memset(b->last, 0, sizeof b->last);
        if (b->kind == INTRA_16) {
            memset(b->first, 0, 16 * sizeof b->first[0]);
        }
        values_all(d);
    } else {
        d->last_delta = 0;
    }
    if (!is_intra(b->kind)) {
        return 0;
    }
    b->left = (u8)usable(d, left->kind);
    b->top = (u8)usable(d, up->kind);
    b->corner = (u8)usable(d, d->corner.kind);
    b->right = (u8)usable(d, up[1].kind);
    return modes_allowed(b) ? 0 : -1;
}

// Draws the blocks that were read
FAST int is_same(const Block *b) {
    return (b->kind == INTER || b->kind == SKIPPED) && !b->shape && !b->cbp && !(b->mv[0].x | b->mv[0].y);
}

APART void batch_make(Decoder *d, u32 count) {
    Block *b = d->batch;
    u32 n;
    d->tile_x = 0;
    for (; count; --count, ++b) {
        if (b->kind == RAW) {
            raw_make(d, b);
        } else if (is_intra(b->kind)) {
            intra_make(d, b);
        } else if (is_same(b)) {
            for (n = 1; n < count && is_same(b + n) && b[n].x && b[n].ref[0] == b->ref[0]; ++n) {
            }
            blocks_same(d, &d->refs[b->ref[0]]->p, b->x, b->y, n);
            b += n - 1;
            count -= n - 1;
        } else {
            inter_make(d, b);
        }
    }
}

// ---- which earlier pictures there are (8.2.4 and 8.2.5)

// How long ago, in pictures: the number of a picture that came before the counter started again is negative
static i32 picture_number(const Decoder *d, const Frame *f, u32 number) {
    return f->number > number ? (i32)f->number - (i32)(1u << d->number_bits) : (i32)f->number;
}

static void refs_usual(Decoder *d, u32 current) {
    u32 i, k, n = 0;
    memset(d->refs, 0, sizeof d->refs);
    for (k = 0; k < 2; ++k) {
        u32 start = n;
        for (i = 0; i < FRAMES; ++i) {
            Frame *f = d->frames + i;
            u32 at = n;
            if (!f->kept || f->for_long != k || f == d->now) {
                continue;
            }
            // the newest first, and of those that are kept for long the lowest number
            while (at > start && (k ? d->refs[at - 1]->long_term > f->long_term
                                    : picture_number(d, d->refs[at - 1], current) < picture_number(d, f, current))) {
                d->refs[at] = d->refs[at - 1];
                --at;
            }
            d->refs[at] = f;
            ++n;
        }
    }
}

static Frame *frame_find(Decoder *d, u32 for_long, i32 n, u32 current) {
    u32 i;
    for (i = 0; i < FRAMES; ++i) {
        Frame *f = d->frames + i;
        if (f->kept && f->for_long == for_long && f != d->now &&
            (for_long ? (i32)f->long_term : picture_number(d, f, current)) == n) {
            return f;
        }
    }
    return NULL;
}

// 8.2.4.3: the slice wants another order
static int refs_change(Decoder *d, Bits *b, u32 current) {
    i32 predicted = (i32)current, all = (i32)(1u << d->number_bits);
    u32 at = 0, kind, v, i, k;
    while ((kind = number(b)) != 3) {
        Frame *f;
        if (kind > 3 || at >= d->ref_count || b->over) {
            return -1;
        }
        v = number(b);
        if (kind == 2) {
            f = frame_find(d, 1, (i32)v, current);
        } else {
            predicted += kind ? (i32)v + 1 : -(i32)v - 1;
            predicted += predicted < 0 ? all : predicted >= all ? -all : 0;
            f = frame_find(d, 0, predicted > (i32)current ? predicted - all : predicted, current);
        }
        if (!f) {
            return -1;
        }
        // it comes to this place, and the others move up
        for (i = d->ref_count; i > at; --i) {
            d->refs[i] = d->refs[i - 1];
        }
        d->refs[at++] = f;
        for (i = k = at; i <= d->ref_count; ++i) {
            if (d->refs[i] != f) {
                d->refs[k++] = d->refs[i];
            }
        }
    }
    return 0;
}

// The oldest one goes when there are too many
static void window_slide(Decoder *d, u32 current) {
    Frame *oldest = NULL;
    u32 i, n = 0;
    for (i = 0; i < FRAMES; ++i) {
        Frame *f = d->frames + i;
        if (!f->kept || f == d->now) {
            continue;
        }
        ++n;
        if (!f->for_long && (!oldest || picture_number(d, f, current) < picture_number(d, oldest, current))) {
            oldest = f;
        }
    }
    if (n >= d->most_refs && oldest) {
        oldest->kept = 0;
    }
}

typedef struct {
    u32 kind, a, b;
} Order;

// 7.3.3.3 and 8.2.5: what to keep after this picture
static void keep(Decoder *d, const Order *orders, u32 count, u32 current, int idr, int idr_long) {
    u32 i, k;
    Frame *f;
    d->now->kept = 1;
    d->now->for_long = 0;
    d->now->number = current;
    if (idr) {
        for (i = 0; i < FRAMES; ++i) {
            d->frames[i].kept = d->frames + i == d->now;
        }
        d->now->for_long = (u8)idr_long;
        d->now->long_term = 0;
        return;
    }
    if (!count) {
        window_slide(d, current);
    }
    for (i = 0; i < count; ++i) {
        const Order *o = orders + i;
        switch (o->kind) {
        case 1:
        case 3:
            f = frame_find(d, 0, (i32)current - (i32)o->a - 1, current);
            for (k = 0; o->kind == 3 && k < FRAMES; ++k) {
                if (d->frames[k].kept && d->frames[k].for_long && d->frames[k].long_term == o->b) {
                    d->frames[k].kept = 0;
                }
            }
            if (f) {
                f->kept = o->kind == 3;
                f->for_long = o->kind == 3;
                f->long_term = o->b;
            }
            break;
        case 2:
            f = frame_find(d, 1, (i32)o->a, current);
            if (f) {
                f->kept = 0;
            }
            break;
        case 4:
        case 5:
        case 6:
            for (k = 0; k < FRAMES; ++k) {
                f = d->frames + k;
                if (f != d->now && f->kept &&
                    (o->kind == 5 || (f->for_long && (o->kind == 4 ? f->long_term >= o->a : f->long_term == o->a)))) {
                    f->kept = 0;
                }
            }
            if (o->kind == 5) {
                d->now->number = 0;
            }
            if (o->kind == 6) {
                d->now->for_long = 1;
                d->now->long_term = o->a;
            }
            break;
        }
    }
    // a damaged stream must not fill the memory
    for (i = k = 0; i < FRAMES; ++i) {
        k += d->frames[i].kept && d->frames + i != d->now;
    }
    if (k >= MOST_REFS) {
        window_slide(d, current);
    }
}

// Of the free ones the newest: the most blocks in it are still right
static Frame *frame_free(Decoder *d) {
    Frame *best = NULL;
    u32 i;
    for (i = 0; i < FRAMES; ++i) {
        Frame *f = d->frames + i;
        if (!f->kept && f != d->shown && f != d->pending && (!best || f->age > best->age)) {
            best = f;
        }
    }
    return best;
}

// ---- a slice, which is a whole picture (7.3.3, 7.3.4)

// What depends on the settings of the picture
static void strengths_set(Decoder *d, int smooth_a, int smooth_b) {
    int i, a, k;
    d->quiet = 0;
    for (i = 0; i < 52; ++i) {
        Strength *s = d->strengths + i;
        a = limit(i + smooth_a, 0, 51);
        s->b = BETA[limit(i + smooth_b, 0, 51)];
        s->a = s->b ? ALPHA[a] : 0;
        for (k = 0; k < 3; ++k) {
            s->most[k] = LIMIT[a][k];
        }
        for (k = 0; k < 2; ++k) {
            d->colour_qps[k][i] = COLOUR_QP[limit(i + d->colour_shift[k], 0, 51)];
        }
    }
    while (d->quiet < 52 && !d->strengths[d->quiet].a && !d->strengths[d->colour_qps[0][d->quiet]].a &&
           !d->strengths[d->colour_qps[1][d->quiet]].a) {
        ++d->quiet;
    }
}

#include "video_chip.c"

static int slice_blocks(Decoder *d) {
    u32 x, y, i, n, end, load, smoothed;
    for (x = 0; x <= d->w; ++x) {
        d->above[x].kind = NONE;
        d->above[x].cbp = 15; // the four quarters count as having values, the colours do not
        d->above[x].big = d->above[x].colour_mode = d->above[x].coded = d->above[x].colour_coded = 0;
        d->above[x].ref[0] = d->above[x].ref[1] = GONE;
        for (i = 0; i < 4; ++i) {
            d->above[x].mode[i] = -1;
            d->above[x].diff[i][0] = d->above[x].diff[i][1] = 0;
            d->above[x].mv[i].x = d->above[x].mv[i].y = 0;
        }
    }
    for (x = y = n = load = smoothed = 0; y < d->h;) {
        if (!x) {
            d->left = d->corner = d->above[d->w];
        }
        d->r.to = n ? d->r.to : d->chip ? kept_values(d) : d->values;
        d->b = (d->chip && d->set ? d->batch_2 : d->batch) + n;
        d->b->x = x;
        d->b->y = y;
        if (block_read(d) || d->r.at > d->r.end + 4) {
            // damaged: this one is not drawn
            if (d->chip) {
                return 0;
            }
            batch_make(d, n);
            return (int)(y * d->w + x);
        }
        if (d->chip) {
            chip_block_put(d);
        } else if (d->smooth) {
            edges_set(d);
        }
        sides_set(d);
        end = ends(d);
        if (d->chip) {
            // only what the processor finishes later is kept
            if (is_intra(d->b->kind) || (d->b->big && d->b->cbp & 15)) {
                ++n;
            } else {
                d->r.to = (u32 *)d->b->values;
            }
            if (++x == d->w) {
                x = 0;
                ++y;
                if (d->chip_bad || (y < d->h && chip_full(d))) {
                    return 0;
                }
            }
            if (end) {
                break;
            }
            continue;
        }
        ++n;
        load += d->b->kind == SKIPPED ? 1 : FULL;
        if (++x == d->w) {
            x = 0;
            ++y;
        }
        if (load >= BATCH || end || (!x && (y == d->h || y - smoothed >= ROWS))) {
            batch_make(d, n);
            n = load = 0;
            // a row waits until the next one is drawn, because that is predicted from what it was before
            for (; smoothed + 1 < y || (y == d->h && smoothed < y); ++smoothed) {
                if (d->smooth) {
                    smooth_row(d, smoothed);
                }
            }
        }
        if (end) {
            break;
        }
    }
    d->complete = end && y == d->h;
    d->chip_kept = n;
    return (int)(y * d->w + x);
}

static int chip_picture(Decoder *d);

static int slice(Decoder *d, Bits *b, u32 important, int idr) {
    Order orders[32];
    u32 kind, current, i, count = 0, start = 0, n, all;
    int idr_long = 0, smooth_a, smooth_b;
    Frame *from;
    if (!d->ready || !d->pps_ready) {
        return -1;
    }
    // one slice for each picture
    if (number(b)) {
        return -1;
    }
    kind = number(b) % 5;
    number(b);
    if (kind != 0 && kind != 2) {
        return -1;
    }
    d->intra_only = kind == 2;
    current = bits(b, d->number_bits);
    if (idr) {
        number(b);
        for (i = 0; i < FRAMES; ++i) {
            d->frames[i].kept = 0;
        }
    }
    if (d->order_kind == 0) {
        bits(b, d->order_bits);
        if (d->order_extra) {
            signed_number(b);
        }
    } else if (d->order_kind == 1 && !d->order_fixed) {
        signed_number(b);
        if (d->order_extra) {
            signed_number(b);
        }
    }
    if (d->redundant && number(b)) {
        return 0;
    }
    d->now = NULL;
    all = 1u << d->number_bits;
    if (!idr && current != d->last_number && current != (d->last_number + 1) % all) {
        // 8.2.5.2: pictures are missing. When that is allowed, older ones go to make room for them
        // shortcut: the missing ones get no place in the list. An iPhone never leaves any out
        if (!d->gaps) {
            return -1;
        }
        for (i = (d->last_number + 1) % all, n = 0; i != current && n < MOST_REFS; i = (i + 1) % all, ++n) {
            window_slide(d, current);
        }
    }
    d->ref_count = d->refs_usual;
    if (!d->intra_only) {
        if (bit(b)) {
            d->ref_count = number(b) + 1;
        }
        if (d->ref_count > 32) {
            return -1;
        }
        refs_usual(d, current);
        if (bit(b) && refs_change(d, b, current)) {
            return -1;
        }
        if (!d->refs[0]) {
            return -1;
        }
    }
    if (important) {
        if (idr) {
            bit(b);
            idr_long = (int)bit(b);
        } else if (bit(b)) {
            while (count < 32 && (orders[count].kind = number(b)) != 0) {
                Order *o = orders + count;
                o->a = o->kind != 5 ? number(b) : 0;
                o->b = o->kind == 3 ? number(b) : 0;
                ++count;
                if (b->over) {
                    return -1;
                }
            }
        }
    }
    if (!d->intra_only) {
        start = 1 + number(b);
    }
    d->qp = (u32)(d->qp_start + signed_number(b));
    d->smooth = 1;
    smooth_a = smooth_b = 0;
    if (d->smooth_control) {
        d->smooth = number(b) != 1;
        if (d->smooth) {
            smooth_a = signed_number(b) * 2;
            smooth_b = signed_number(b) * 2;
        }
    }
    if (b->over || start > 3 || d->qp > 51) {
        return -1;
    }
    d->now = frame_free(d);
    if (!d->now && d->pending) {
        h264_finish(d);
        d->now = frame_free(d);
    }
    if (!d->now) {
        return -1;
    }
    from = d->shown;
    d->last_delta = 0;
    contexts_start(d, start);
    strengths_set(d, smooth_a, smooth_b);
    reader_start(&d->r, b->at, b->end);
    d->complete = 0;
    i = d->qp;
    if (!d->intra_only && d->work && chip_picture(d)) {
        n = d->w * d->h;
    } else {
        // from the start, without the chip
        h264_finish(d);
        from = d->shown;
        d->qp = i;
        d->last_delta = d->complete = 0;
        contexts_start(d, start);
        reader_start(&d->r, b->at, b->end);
        for (i = 0; !d->intra_only && i < d->ref_count; ++i) {
            if (d->refs[i]) {
                planar_need(d, d->refs[i]);
            }
        }
        // the attempt with the chip has already numbered the blocks, and the pixels of the chip are not here
        if (!d->intra_only || !d->now->planar_good) {
            memset(d->now->p.ids, 0, d->w * d->h * 4);
        }
        n = (u32)slice_blocks(d);
        d->now->chip_good = d->now->bordered = 0;
        d->now->planar_good = 1;
        if (from && !d->complete) {
            planar_need(d, from);
        }
    }
    if (!d->complete) {
        // damaged: the rest stays as it was
        for (i = n; from && i < d->w * d->h; ++i) {
            blocks_same(d, &from->p, i % d->w, i / d->w, 1);
        }
    }
    if (important) {
        keep(d, orders, count, current, idr, idr_long);
        d->last_number = d->now->number;
    }
    d->now->age = ++d->age;
    if (d->pending && d->pending == d->now) {
        d->now = NULL;
        return 2;
    }
    if (d->complete) {
        d->shown = d->now;
        ++d->count;
    }
    d->now = NULL;
    return d->complete ? 1 : -1;
}

int h264_nal(Decoder *d, const u8 *nal, int n) {
    Bits b;
    if (n < 2) {
        return 0;
    }
    b.at = nal + 1;
    b.end = nal + n;
    b.byte = b.left = b.over = 0;
    switch (nal[0] & 31) {
    case 1:
    case 5:
        return slice(d, &b, nal[0] >> 5 & 3, (nal[0] & 31) == 5);
    case 7:
        return read_sps(d, &b);
    case 8:
        return read_pps(d, &b);
    }
    return 0;
}

// A picture with the chip. 0: it is to be read again, without the chip
static int chip_picture(Decoder *d) {
    u32 i, n, set, *map;
    if (d->colour_shift[0] || d->colour_shift[1]) {
        ++d->chip_not; // there is no known way to tell the chip about it
        return 0;
    }
    for (i = 0; i < d->ref_count; ++i) {
        if (d->refs[i]) {
            chip_need(d, d->refs[i]);
        }
    }
    d->set ^= 1;
    d->chip = 1;
    chip_start(d);
    n = (u32)slice_blocks(d);
    d->chip = 0;
    if (n != d->w * d->h || !d->complete || d->chip_bad) {
        d->set ^= 1;
        ++d->chip_not;
        return 0;
    }
    d->val.to[0] = d->val.bits;
    d->val.to[1] = d->vec.to[1] = 0;
    d->vec.to[0] = d->vec.bits;
    // the chip has to be done with the picture before this one, because this one is made from it
    set = d->set;
    h264_finish(d);
    if (!d->work) {
        return 0;
    }
    for (i = 0; i < d->ref_count; ++i) {
        if (d->outside >> i & 1 && !d->refs[i]->bordered) {
            chip_border(d, d->refs[i]);
        }
    }
    map = vectors_of(d, set) + CHIP_VECTORS_ROOM / 4;
    map[0] = d->work->physical + (u32)((u8 *)vectors_of(d, set) - d->work->at);
    map[1] = d->work->physical + (u32)((u8 *)values_of(d, set) - d->work->at);
    // An empty part of 32 bytes after the end would never be read, and then the chip does not say that it is done
    map[2] = chip_words(&d->vec, vectors_of(d, set)) << 16 | (d->w * d->h - 1);
    map[3] = chip_words(&d->val, values_of(d, set)) << 8;
    d->pending = d->now;
    d->pending_set = set;
    d->pending_count = d->chip_kept;
    d->now->chip_good = 1;
    d->now->planar_good = d->now->bordered = 0;
    ++d->chip_pictures;
    d->work->draw(d->w, d->h, (u32)((u8 *)map - d->work->at), (u32)(d->now->chip - d->work->at));
    return 1;
}

int h264_finish(Decoder *d) {
    Frame *now = d->now;
    int answer;
    if (!d->pending) {
        return 0;
    }
    answer = d->work->wait();
    d->now = d->pending;
    if (answer < 0) {
        // the chip stopped in this picture: how far did it come? Afterwards the picture is whole
        u32 wrong = d->blocks_wrong, first = d->first_wrong;
        d->blocks_wrong = 0;
        chip_fake(d, 1);
        ++d->stopped;
        d->stopped_wrong += d->blocks_wrong;
        d->stopped_first = d->blocks_wrong ? d->first_wrong : d->w * d->h;
        d->blocks_wrong = wrong;
        d->first_wrong = first;
    } else if (!answer || d->chip_pictures <= CHECKED_FIRST || d->chip_pictures % CHECKED_EACH == 0) {
        d->blocks_checked += d->w * d->h;
        chip_fake(d, answer > 0);
    }
    d->chip = 1;
    chip_after(d, d->pending_count);
    d->chip = 0;
    d->shown = d->pending;
    ++d->count;
    d->pending = NULL;
    d->now = now;
    if (!answer || d->blocks_wrong) {
        d->work = NULL;
    }
    return 1;
}

int h264_waiting(const Decoder *d) {
    return d->pending != NULL;
}

u32 h264_count(const Decoder *d) {
    return d->count;
}

const Picture *h264_laid(Decoder *d) {
    Frame *f = d->shown;
    if (!f || !f->chip) {
        return NULL;
    }
    chip_need(d, f);
    return &f->q;
}

u32 h264_chip_need(int w, int h) {
    (void)w;
    return FRAMES * chip_frame((u32)(h + 15) / 16) + 2 * TEXT_BYTES;
}

void h264_chip(Decoder *d, const ChipWork *work) {
    h264_finish(d);
    d->work = work;
    chip_places(d);
}

void h264_chip_report(const Decoder *d, u32 *to) {
    to[0] = d->chip_pictures;
    to[1] = d->chip_not;
    to[2] = d->blocks_checked;
    to[3] = d->blocks_wrong;
    to[4] = d->first_wrong;
    to[5] = d->stopped;
    to[6] = d->stopped_wrong;
    to[7] = d->stopped_first;
}

// Where the pictures of the chip are
static void chip_places(Decoder *d) {
    u32 i;
    if (d->work && d->w && (d->w > 50 || h264_chip_need((int)d->w * 16, (int)d->h * 16) > d->work->size)) {
        d->work = NULL;
    }
    for (i = 0; i < FRAMES && d->work && d->w; ++i) {
        Frame *f = &d->frames[i];
        f->chip = d->work->at + i * chip_frame(d->h);
        f->q = f->p;
        f->q.y = chip_light(d, f, 0, 0);
        f->q.uv = chip_colour(d, f, 0, 0);
        f->q.stride = (int)LINE;
        f->q.u = f->q.v = NULL;
    }
}
