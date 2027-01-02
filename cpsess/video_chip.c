// The part of the decoder that hands blocks from earlier pictures to the video chip. Part of h264.c.
//
// The processor reads the bits, writes for the chip what each block needs (values and vectors), and afterwards adds
// what the chip cannot do: 8x8 values, and blocks that are predicted from their neighbours. A picture that needs
// smoothing starts again without the chip.
//
// Copyright (c) 2026 ewblom. Licence: GPL-3.0, see the file LICENSE. Sources of others: THIRD_PARTY_NOTICES.md.

int h264_finish(Decoder *d);

FAST void emit(Writer *w, u32 v, u32 n) {
    w->bits |= v << w->used;
    w->used += n;
    if (w->used >= 32) {
        *w->to++ = w->bits;
        w->used -= 32;
        w->bits = w->used ? v >> (n - w->used) : 0;
    }
}

// ---- pictures in the layout of the chip: a border around, the two colours in turn

#define LINE     1024u
#define LIGHT_AT (48 * LINE + 24)
#define ROOM     24 // so far outside the picture a block may lie

static u32 chip_colours(const Decoder *d) {
    return (d->h * 16 + 96) * LINE;
}

FAST u8 *chip_light(const Decoder *d, const Frame *f, u32 x, u32 y) {
    return f->chip + LIGHT_AT + y * 16 * LINE + x * 16;
}

FAST u8 *chip_colour(const Decoder *d, const Frame *f, u32 x, u32 y) {
    return f->chip + chip_colours(d) + 24 * LINE + 24 + y * 8 * LINE + x * 16;
}

// four pixels of blue and four of red in turn
FAST void in_turn(u32 *to, u32 a, u32 b) {
    to[0] = (a & 255) | (a & 0xFF00) << 8 | (b & 255) << 8 | (b & 0xFF00) << 16;
    a >>= 16;
    b >>= 16;
    to[1] = (a & 255) | (a & 0xFF00) << 8 | (b & 255) << 8 | (b & 0xFF00) << 16;
}

APART void chip_store(Decoder *d, const Block *b) {
    const u32 *u = (const u32 *)colour_tile(d);
    u32 *to = (u32 *)chip_colour(d, d->now, b->x, b->y);
    int h;
    copy_16(chip_light(d, d->now, b->x, b->y), LINE, light_tile(d), TILE);
    for (h = 8; h; --h, to += LINE / 4, u += TILE / 4) {
        in_turn(to, u[0], u[4]);
        in_turn(to + 2, u[1], u[5]);
    }
    d->tile_x = b->y * d->w + b->x + 1;
}

APART void chip_border_load(Decoder *d, const Block *b) {
    const u8 *at = chip_light(d, d->now, b->x, b->y), *c = chip_colour(d, d->now, b->x, b->y);
    u8 *to = light_tile(d), *u = colour_tile(d), *v = u + 16;
    int i, in_tile = d->tile_x == b->y * d->w + b->x;
    if (b->y) {
        const u32 *from = (const u32 *)(at - LINE);
        for (i = 0; i < (b->x + 1 < d->w ? 6 : 4); ++i) {
            ((u32 *)(to - TILE))[i] = from[i];
        }
        for (i = 0; i < 8; ++i) {
            u[i - TILE] = c[2 * i - (int)LINE];
            v[i - TILE] = c[2 * i + 1 - (int)LINE];
        }
    }
    if (!b->x) {
        return;
    }
    to[-1 - TILE] = b->y ? at[-1 - (int)LINE] : 0;
    u[-1 - TILE] = b->y ? c[-2 - (int)LINE] : 0;
    v[-1 - TILE] = b->y ? c[-1 - (int)LINE] : 0;
    if (in_tile) {
        for (i = 0; i < 16; ++i) {
            to[i * TILE - 1] = to[i * TILE + 15];
        }
        for (i = 0; i < 8; ++i) {
            u[i * TILE - 1] = u[i * TILE + 7];
            v[i * TILE - 1] = v[i * TILE + 7];
        }
        return;
    }
    for (i = 0; i < 16; ++i) {
        to[i * TILE - 1] = at[i * (int)LINE - 1];
    }
    for (i = 0; i < 8; ++i) {
        u[i * TILE - 1] = c[i * (int)LINE - 2];
        v[i * TILE - 1] = c[i * (int)LINE - 1];
    }
}

FAST void repeated(u32 *to, u32 v, int n) {
    while (n--) {
        *to++ = v;
    }
}

// The edges go on outside the picture. Only when a vector points there
static void chip_border(Decoder *d, Frame *f) {
    u32 k, y, w = d->w * 16;
    for (k = 0; k < 2; ++k) {
        u8 *at = k ? chip_colour(d, f, 0, 0) : chip_light(d, f, 0, 0), *first = at - ROOM, *last;
        u32 h = d->h * (k ? 8 : 16);
        for (y = 0; y < h; ++y, at += LINE) {
            repeated((u32 *)(at - ROOM), k ? *(u16 *)at * 0x10001u : *at * 0x01010101u, ROOM / 4);
            repeated((u32 *)(at + w), k ? *(u16 *)(at + w - 2) * 0x10001u : at[w - 1] * 0x01010101u, ROOM / 4);
        }
        last = at - ROOM - LINE;
        for (y = 1; y <= ROOM / (k + 1); ++y) {
            memcpy(first - y * LINE, first, w + 2 * ROOM);
            memcpy(last + y * LINE, last, w + 2 * ROOM);
        }
    }
    f->bordered = 1;
}

// From one layout to the other, for the pictures that the processor draws alone
static void chip_need(Decoder *d, Frame *f) {
    u32 y, x;
    if (f->chip_good) {
        return;
    }
    for (y = 0; y < d->h * 16; ++y) {
        memcpy(chip_light(d, f, 0, 0) + y * LINE, f->p.y + y * (u32)f->p.stride, d->w * 16);
    }
    for (y = 0; y < d->h * 8; ++y) {
        const u32 *u = (const u32 *)(f->p.u + y * (u32)f->p.cstride),
                  *v = (const u32 *)(f->p.v + y * (u32)f->p.cstride);
        u32 *to = (u32 *)(chip_colour(d, f, 0, 0) + y * LINE);
        for (x = 0; x < d->w * 2; ++x) {
            in_turn(to + 2 * x, u[x], v[x]);
        }
    }
    f->chip_good = 1;
    f->bordered = 0;
}

static void planar_make(const Decoder *d, const Frame *f) {
    u32 y, x;
    for (y = 0; y < d->h * 16; ++y) {
        memcpy(f->p.y + y * (u32)f->p.stride, chip_light(d, f, 0, 0) + y * LINE, d->w * 16);
    }
    for (y = 0; y < d->h * 8; ++y) {
        const u8 *from = chip_colour(d, f, 0, 0) + y * LINE;
        for (x = 0; x < d->w * 8; ++x) {
            f->p.u[y * (u32)f->p.cstride + x] = from[2 * x];
            f->p.v[y * (u32)f->p.cstride + x] = from[2 * x + 1];
        }
    }
}

static void planar_need(Decoder *d, Frame *f) {
    if (!f->planar_good) {
        planar_make(d, f);
        f->planar_good = 1;
    }
}

// ---- what the chip reads

// One list of levels. They lie from the last place to the first, which is also the order of the chip
FAST void put_list(Decoder *d, Writer *w, const u32 *from, const u32 *end, u32 most) {
    const u32 *p = end - 1;
    u32 map = 1, k = 1, place;
    for (; p != from; --p, ++k) {
        map |= 1u << (((*p >> 1) + k) & 31);
    }
    place = *p >> 1 & 127;
    if (place == most - 1) {
        emit(w, map, place + k);
    } else {
        emit(w, map | 3u << (place + k), place + k + 2);
    }
    for (; p != end; ++p) {
        i32 level = (i32)*p >> 16;
        if ((u32)(level + 127) <= 253) {
            emit(w, (u32)level & 255, 8);
        } else {
            emit(w, 0x7F | ((u32)level & 0x1FFF) << 8, 21);
            d->chip_bad |= (u32)(level + 4096) > 8191;
        }
    }
}

#define S(i) 1 << 16 | 2 * (i)
static const u32 SCAN[16] = {S(0), S(1), S(2),  S(3),  S(4),  S(5),  S(6),  S(7),
                             S(8), S(9), S(10), S(11), S(12), S(13), S(14), S(15)};
static const u32 SCAN_1[16] = {0,    S(0), S(1), S(2),  S(3),  S(4),  S(5),  S(6),
                               S(7), S(8), S(9), S(10), S(11), S(12), S(13), S(14)};
#undef S

// Reads one list and passes it on. 1: it was not empty
FAST u32 passed_on(Decoder *d, Writer *w, u32 kind, const u32 *scan, u32 first, u32 most, u32 near) {
    u32 *list = d->r.to;
    if (!values_4(d, kind, scan, first, most, near)) {
        emit(w, 0, 1);
        return 0;
    }
    put_list(d, w, list, d->r.to, most);
    d->r.to = list;
    return 1;
}

FAST void put_head(Decoder *d, Writer *w, u32 cbp) {
    emit(w, 1 | d->qp << 31, 32);
    if (!d->chip_begun) {
        d->chip_begun = 1;
        emit(w, d->qp >> 1, 5);
        emit(w, 0x200003, 31);
        emit(w, (cbp | (cbp > 15 ? 48 : 0)) << 9, 16);
        return;
    }
    emit(w, d->qp >> 1 | (cbp | (cbp > 15 ? 48 : 0)) << 15, 22);
}

// Like light_read
APART void chip_light_read(Decoder *d, Writer *w, u32 left, u32 up) {
    static const u8 BIT[16] = {6, 7, 11, 12, 8, 9, 13, 14, 16, 17, 21, 22, 18, 19, 23, 24};
    Block *b = d->b;
    u32 near = up << 1 | (left & 1) << 5 | (left & 2) << 9 | (left & 4) << 13 | (left & 8) << 17, k;
    for (k = 0; k < 16; ++k) {
        u32 at = BIT[k];
        if (!(b->cbp >> (k >> 2) & 1)) {
            k += 3;
            continue;
        }
        near |= passed_on(d, w, LIGHT_4, SCAN, 0, 16, (near >> (at - 1) & 1) | (near >> (at - 5) & 1) << 1) << at;
    }
    b->coded = (u16)((near >> 6 & 15) | (near >> 7 & 0xF0) | (near >> 8 & 0xF00) | (near >> 9 & 0xF000));
}

// Like colour_read
APART void chip_colour_read(Decoder *d, Writer *w) {
    Block *b = d->b;
    const Side *left = &d->left, *up = d->above + b->x;
    u32 i, k, coded = 0, left_dc = left->kind == NONE ? 0 : left->dc, up_dc = up->kind == NONE ? 0 : up->dc;
    u32 left_ac = left->kind == NONE ? 0 : left->colour_coded, up_ac = up->kind == NONE ? 0 : up->colour_coded;
    emit(w, 1, 1);
    for (i = 0; i < 2; ++i) {
        b->dc |= passed_on(d, w, COLOUR_DC, SCAN, 0, 4, (left_dc >> (i + 1) & 1) + 2 * (up_dc >> (i + 1) & 1))
                 << (i + 1);
    }
    if (!(b->cbp & 0x20)) {
        emit(w, 0, 8);
        return;
    }
    for (i = 0; i < 2; ++i) {
        u32 mine = 0, a = left_ac >> 2 * i, c = up_ac >> 2 * i;
        for (k = 0; k < 4; ++k) {
            u32 near_a = k & 1 ? mine >> (k - 1) : a >> (k >> 1), near_b = k & 2 ? mine >> (k - 2) : c >> (k & 1);
            mine |= passed_on(d, w, COLOUR_AC, SCAN_1, 1, 15, (near_a & 1) + 2 * (near_b & 1)) << k;
        }
        coded |= mine << 4 * i;
    }
    b->colour_coded = coded;
}

// The values of a block from an earlier picture. The 8x8 ones stay with the processor
APART void chip_values_read(Decoder *d) {
    Block *b = d->b;
    const Side *left = &d->left, *up = d->above + b->x;
    Writer w = d->val;
    put_head(d, &w, b->big ? b->cbp & 48 : b->cbp);
    if (b->cbp & 15) {
        u32 a = left->kind == NONE ? 0 : left->coded, c = up->kind == NONE ? 0 : up->coded;
        if (b->big) {
            memset(b->last, 0, 16);
            light_read(d, a, c);
        } else {
            chip_light_read(d, &w, a, c);
        }
    }
    if (b->cbp >> 4) {
        chip_colour_read(d, &w);
    } else {
        emit(&w, 0, 1);
    }
    d->val = w;
}

FAST int clamped(int at, int most) {
    // further outside there is nothing but the edge, so the whole pixels do not matter
    return at<-20 * 4 ? -20 * 4 + (at & 7) : at>(most + 4) * 4 ? (most + 4) * 4 + (at & 7) : at;
}

FAST Vector chip_vector(Decoder *d, const Block *b, Vector v, int ref, int x, int y) {
    int px = ((int)b->x * 16 + x) * 4 + v.x, py = ((int)b->y * 16 + y) * 4 + v.y;
    int w = (int)d->w * 16, h = (int)d->h * 16;
    // with the pixels around it: outside at all?
    if (px < 8 || py < 8 || px > (w - 20) * 4 || py > (h - 20) * 4) {
        d->outside |= 1u << ref;
        v.x = (i16)(v.x + clamped(px, w) - px);
        v.y = (i16)(v.y + clamped(py, h) - py);
    }
    return v;
}

FAST void put_vector(Decoder *d, Writer *w, const Block *b, Vector v, int ref, int x, int y) {
    v = chip_vector(d, b, v, ref, x, y);
    emit(w, ((u32)v.x & 0x3FFF) | ((u32)v.y & 0x3FFF) << 14, 28);
    emit(w, (u32)ref, 6);
}

static int all_equal(const Block *b) {
    const u32 *v = (const u32 *)b->mv, first = v[0];
    int i;
    if (*(const u32 *)b->ref != (u32)(u8)b->ref[0] * 0x01010101u) {
        return 0;
    }
    for (i = 1; i < 16; ++i) {
        if (v[i] != first) {
            return 0;
        }
    }
    return 1;
}

APART void chip_parts_put(Decoder *d, const Block *b, u32 last) {
    Writer w = d->vec;
    // a zero for "no new list of earlier pictures", except in the first block, then the kind of the block
    u32 i, k, sub[4], first = !(b->x | b->y);
    if (b->shape < 3) {
        emit(&w, (b->shape == 1 ? 0x12u : 0x22u) << 1 >> first, 12 - first);
    } else {
        for (i = 0; i < 4; ++i) {
            const u32 *v = (const u32 *)b->mv + (i >> 1) * 8 + (i & 1) * 2;
            sub[i] = b->sub[i] == 3 && v[0] == v[1] && v[0] == v[4] && v[0] == v[5] ? 0 : b->sub[i];
        }
        emit(&w, (0x32u << 1 | sub[0] << 7 | sub[1] << 9 | sub[2] << 11 | sub[3] << 13) >> first, 20 - first);
    }
    emit(&w, b->x | b->y << 9, 24);
    if (b->shape == 1) {
        put_vector(d, &w, b, b->mv[0], b->ref[0], 0, 0);
        put_vector(d, &w, b, b->mv[8], b->ref[2], 0, 8);
    } else if (b->shape == 2) {
        put_vector(d, &w, b, b->mv[0], b->ref[0], 0, 0);
        put_vector(d, &w, b, b->mv[2], b->ref[1], 8, 0);
    } else {
        for (i = 0; i < 4; ++i) {
            for (k = 0; k < 4; ++k) {
                u32 x = (i & 1) * 2 + (k & 1), y = (i >> 1) * 2 + (k >> 1);
                if (!((k & 1 && sub[i] < 2) || (k & 2 && !(sub[i] & 1)))) {
                    put_vector(d, &w, b, b->mv[4 * y + x], b->ref[i], (int)x * 4, (int)y * 4);
                }
            }
        }
    }
    emit(&w, last, 1);
    d->vec = w;
}

// After a block was read: its vectors, and its values when there are none
FAST void chip_block_put(Decoder *d) {
    const Block *b = d->b;
    int intra = is_intra(b->kind);
    u32 last = b->y * d->w + b->x + 1 == d->w * d->h, *id = d->now->p.ids + b->y * d->w + b->x;
    Writer w = d->val;
    if (d->smooth && d->qp >= d->quiet) {
        d->chip_bad = 1;
    }
    if (intra || !b->cbp) {
        put_head(d, &w, 0);
        emit(&w, last << 1, 2);
    } else {
        emit(&w, last, 1);
    }
    d->val = w;
    if (!intra && !b->cbp && !b->shape && !(b->mv[0].x | b->mv[0].y)) {
        *id = d->refs[b->ref[0]]->p.ids[b->y * d->w + b->x];
    } else {
        *id = ++d->next_id;
    }
    if (intra || !b->shape || all_equal(b)) {
        Vector v = {0, 0};
        u32 ref = 0, first = !(b->x | b->y);
        w = d->vec;
        if (!intra) {
            v = b->mv[0];
            ref = (u32)b->ref[0];
            v = chip_vector(d, b, v, (int)ref, 0, 0);
        }
        // 1 bit for the list, 11 for the kind, the place, and 6 times 0
        emit(&w, (first ? 2u : 4u) | b->x << (12 - first) | b->y << (21 - first), 32 - first);
        emit(&w, ((u32)v.x & 0x3FFF) << 4 | ((u32)v.y & 0x3FFF) << 18, 32);
        emit(&w, ref | last << 6, 7);
        d->vec = w;
    } else {
        chip_parts_put(d, b, last);
    }
}

static u32 *values_of(const Decoder *d, u32 set) {
    return (u32 *)(d->work->at + FRAMES * chip_frame(d->h) + set * TEXT_BYTES);
}

static u32 *vectors_of(const Decoder *d, u32 set) {
    return values_of(d, set) + CHIP_VALUES_ROOM / 4;
}

FAST u32 *kept_values(Decoder *d) {
    return d->set ? d->values_2 : d->values;
}

// Is there room for another row of blocks, whatever is in it?
static int chip_full(Decoder *d) {
    return (u32)((u8 *)d->val.to - (u8 *)values_of(d, d->set)) + d->w * CHIP_VALUES_MOST > CHIP_VALUES_ROOM ||
           (u32)(d->r.to - kept_values(d)) + d->w * 384 > sizeof d->values / 4;
}

// The length of a text in words, always even and never more than needed
static u32 chip_words(const Writer *w, const u32 *from) {
    return ((u32)(w->to - from) + (w->used != 0) + 1) / 2 * 2;
}

static void chip_start(Decoder *d) {
    u32 i, n = 0;
    d->val.to = values_of(d, d->set);
    d->vec.to = vectors_of(d, d->set);
    d->val.bits = d->val.used = d->vec.bits = d->vec.used = 0;
    d->chip_bad = d->chip_begun = d->outside = 0;
    for (i = 0; i < d->ref_count; ++i) {
        n = d->refs[i] ? i + 1 : n;
    }
    emit(&d->vec, 1 | (n - 1) << 1, 7);
    for (i = 0; i < n; ++i) {
        u32 at = d->work->physical + (d->refs[i] ? (u32)(d->refs[i]->chip - d->work->at) : 0);
        emit(&d->vec, i | 4 << 6, 21);
        emit(&d->vec, at, 32);
        emit(&d->vec, at + chip_colours(d), 32);
    }
}

// ---- after the chip

APART void chip_large_add(Decoder *d, const Block *b) {
    const u32 *v = b->values;
    u8 *at = chip_light(d, d->now, b->x, b->y), *tile = light_tile(d);
    u32 i, k;
    d->tile_x = 0;
    for (i = 0; i < 4; ++i) {
        u32 *p = (u32 *)(at + (i >> 1) * 8 * LINE + (i & 1) * 8), *t = (u32 *)tile;
        if (!(b->cbp >> i & 1)) {
            continue;
        }
        for (k = 0; k < 8; ++k, p += LINE / 4, t += TILE / 4) {
            t[0] = p[0];
            t[1] = p[1];
        }
        v = add_large(d, b, v, tile, 4 * i);
        p -= 8 * LINE / 4;
        t -= 8 * TILE / 4;
        for (k = 0; k < 8; ++k, p += LINE / 4, t += TILE / 4) {
            p[0] = t[0];
            p[1] = t[1];
        }
    }
}

APART void chip_after(Decoder *d, u32 count) {
    Block *b = d->pending_set ? d->batch_2 : d->batch;
    d->tile_x = 0;
    for (; count; --count, ++b) {
        if (b->kind == INTER) {
            chip_large_add(d, b);
        } else if (b->kind == RAW) {
            raw_make(d, b);
        } else {
            intra_make(d, b);
        }
    }
}

// ---- the chip itself, in software, slowly. It knows only the texts and the earlier pictures. It checks some pictures of the chip,
// and takes over when that does not answer

typedef struct {
    const u32 *words;
    u32 at;
} Text;

static u32 get(Text *t, u32 n) {
    u32 v = 0, i;
    for (i = 0; i < n; ++i, ++t->at) {
        v |= (t->words[t->at >> 5] >> (t->at & 31) & 1) << i;
    }
    return v;
}

static int get_signed(Text *t, u32 n) {
    return (int)(get(t, n) << (32 - n)) >> (32 - n);
}

// 1: the list is not empty
static int get_list(Text *t, int *level, u32 most) {
    u32 i, n = 0, places[16];
    memset(level, 0, 16 * sizeof *level);
    if (!get(t, 1)) {
        return 0;
    }
    for (i = 0; i < most - 1; ++i) {
        if (get(t, 1)) {
            places[n++] = i;
            if (get(t, 1)) {
                break;
            }
        }
    }
    if (i == most - 1) {
        places[n++] = i;
    }
    while (n) {
        int v = get_signed(t, 8);
        level[places[--n]] = v == 0x7F ? get_signed(t, 13) : v;
    }
    return 1;
}

static void fake_add(Decoder *d, u8 *to, const int *level, const u32 *scale, u32 first, int dc) {
    u32 i;
    memset(d->spread, 0, sizeof d->spread);
    for (i = first; i < 16; ++i) {
        d->spread[(scale[i] & 255) >> 1] = (i16)(level[i - first] * (int)(scale[i] >> 16));
    }
    if (first) {
        d->spread[0] = (i16)dc;
    }
    add_4(to, d->spread);
    memset(d->spread, 0, sizeof d->spread);
}

APART void chip_fake(Decoder *d, int compare) {
    static u8 area[3][21 * TILE] __attribute__((aligned(4)));
    Text a = {values_of(d, d->pending_set), 0}, m = {vectors_of(d, d->pending_set), 0};
    const u8 *base = d->work->at - d->work->physical;
    u32 refs[33], colours[33], i, k, p, n = 0;
    Block b;
    memset(&b, 0, sizeof b);
    d->fake_wrong = 0;
    for (i = 0; i < d->w * d->h; ++i) {
        u32 head, qp, cbp, shape, sub[4] = {0, 0, 0, 0}, parts = 0, px[16], py[16], pw[16], ph[16];
        int level[2][16], ac[16];
        u32 last = i + 1 == d->w * d->h;
        if (get(&m, 1)) {
            n = get(&m, 6) + 1;
            for (k = 0; k < n; ++k) {
                d->fake_wrong |= get(&m, 6) != k || get(&m, 15) != 4;
                refs[k] = get(&m, 32);
                colours[k] = get(&m, 32);
            }
            d->fake_wrong |= i != 0;
        }
        d->fake_wrong |= get(&m, 4) != 2;
        shape = get(&m, 2);
        for (k = 0; shape == 3 && k < 4; ++k) {
            sub[k] = get(&m, 2);
        }
        d->fake_wrong |= get(&m, 5) != 0;
        b.x = get(&m, 9);
        b.y = get(&m, 9);
        d->fake_wrong |= b.y * d->w + b.x != i || get(&m, 6);
        if (d->fake_wrong) {
            return;
        }
        for (k = 0; k < (shape == 3 ? 4u : shape ? 2u : 1u); ++k) {
            u32 w = shape == 0 || shape == 1 ? 16 : 8, h = shape == 0 || shape == 2 ? 16 : 8;
            u32 x = shape == 3   ? (k & 1) * 8
                    : shape == 2 ? k * 8
                                 : 0,
                y = shape == 3   ? (k >> 1) * 8
                    : shape == 1 ? k * 8
                                 : 0;
            u32 sw = sub[k] > 1 ? 4 : w, sh = sub[k] & 1 ? 4 : h, u, v;
            for (v = 0; v < h; v += sh) {
                for (u = 0; u < w; u += sw) {
                    px[parts] = x + u;
                    py[parts] = y + v;
                    pw[parts] = sw;
                    ph[parts++] = sh;
                }
            }
        }
        for (p = 0; p < parts; ++p) {
            int vx = get_signed(&m, 14), vy = get_signed(&m, 14), w = (int)pw[p], h = (int)ph[p], x, y, c;
            u32 ref = get(&m, 6);
            const u8 *from;
            if (ref >= n) {
                d->fake_wrong = 2;
                return;
            }
            from = base + refs[ref] + LIGHT_AT + ((int)(b.y * 16 + py[p]) + (vy >> 2) - 2) * (int)LINE +
                   (int)(b.x * 16 + px[p]) + (vx >> 2) - 2;
            for (y = 0; y < h + 5; ++y) {
                for (x = 0; x < w + 5; ++x) {
                    area[0][y * TILE + x] = from[y * (int)LINE + x];
                }
            }
            light_part(light_tile(d) + py[p] * TILE + px[p], TILE, area[0] + 2 * TILE + 2, TILE, vx & 3, vy & 3, w, h);
            from = base + colours[ref] + 24 * LINE + 24 + ((int)(b.y * 8 + py[p] / 2) + (vy >> 3)) * (int)LINE +
                   2 * ((int)(b.x * 8 + px[p] / 2) + (vx >> 3));
            for (c = 0; c < 2; ++c) {
                for (y = 0; y < h / 2 + 1; ++y) {
                    for (x = 0; x < w / 2 + 3; ++x) {
                        area[1 + c][y * TILE + x] = from[y * (int)LINE + 2 * x + c];
                    }
                }
                colour_part(colour_tile(d) + 16 * c + py[p] / 2 * TILE + px[p] / 2, TILE, area[1 + c], TILE,
                            (u32)vx & 7, (u32)vy & 7, w / 2, h / 2);
            }
        }
        d->fake_wrong |= get(&m, 1) != last;
        head = get(&a, 31);
        qp = get(&a, 6);
        if (get(&a, 1)) {
            d->fake_wrong |= i != 0 || get(&a, 16) != 1 || get(&a, 4) || get(&a, 2) != 1 || get(&a, 8);
        }
        d->fake_wrong |= head != 1 || get(&a, 9);
        cbp = get(&a, 6);
        d->fake_wrong |= get(&a, 1);
        for (k = 0; k < 16; ++k) {
            if (cbp >> (k >> 2) & 1 && get_list(&a, level[0], 16)) {
                fake_add(d, light_tile(d) + PIXEL[k], level[0], d->scale_4[qp], 0, 0);
            }
        }
        d->fake_wrong |= get(&a, 1) != (cbp > 15);
        if (cbp > 15) {
            get_list(&a, level[0], 4);
            get_list(&a, level[1], 4);
            for (k = 0; k < 8; ++k) {
                const u32 *scale = d->scale_4[d->colour_qps[k >> 2][qp]];
                const int *c = level[k >> 2];
                int s = (int)(scale[0] >> 16),
                    dc = c[0] + (k & 1 ? -c[1] : c[1]) + (k & 2 ? -c[2] : c[2]) + ((k ^ k >> 1) & 1 ? -c[3] : c[3]);
                get_list(&a, ac, 15);
                fake_add(d, colour_tile(d) + 16 * (k >> 2) + (k & 1) * 4 + (k >> 1 & 1) * 4 * TILE, ac, scale, 1,
                         dc * s >> 1);
            }
        }
        d->fake_wrong |= get(&a, 1) != last;
        if (compare) {
            const u8 *was = chip_light(d, d->now, b.x, b.y), *c = chip_colour(d, d->now, b.x, b.y);
            u32 off = 0;
            for (k = 0; k < 256; ++k) {
                off |= (u32)(was[k / 16 * LINE + k % 16] ^ light_tile(d)[k / 16 * TILE + k % 16]);
            }
            for (k = 0; k < 64; ++k) {
                u32 at = k / 8 * TILE + k % 8;
                off |= (c[k / 8 * LINE + k % 8 * 2] ^ colour_tile(d)[at]) |
                       (c[k / 8 * LINE + k % 8 * 2 + 1] ^ colour_tile(d)[at + 16]);
            }
            if (off && !d->blocks_wrong++) {
                d->first_wrong = i;
            }
        }
        chip_store(d, &b);
    }
}
