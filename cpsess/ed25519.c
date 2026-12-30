// Ed25519 signatures and the X25519 key exchange.
//
// Mbed TLS 3.6 has no Ed25519. The method is that of TweetNaCl (Bernstein and others, public domain): short and without
// secret-dependent branches, not fast.
//
// Copyright (c) 2026 ewblom. Licence: GPL-3.0, see the file LICENSE. Sources of others: THIRD_PARTY_NOTICES.md.

typedef long long Gl;
typedef Gl Gf[16];
static const Gf F0, F1 = {1}, F121665 = {0xDB41, 1},
                    FD = {0x78a3, 0x1359, 0x4dca, 0x75eb, 0xd8ab, 0x4141, 0xa4d,  0x70,
                          0xe898, 0x7779, 0x4079, 0x8cc7, 0xfe73, 0x2b6f, 0x6cee, 0x5203},
                    FD2 = {0xf159, 0x26b2, 0x9b94, 0xebd6, 0xb156, 0x8283, 0x149a, 0xe0,
                           0xd130, 0xeef3, 0x80f2, 0x198e, 0xfce7, 0x56df, 0xd9dc, 0x2406},
                    FX = {0xd51a, 0x8f25, 0x2d60, 0xc956, 0xa7b2, 0x9525, 0xc760, 0x692c,
                          0xdc5c, 0xfdd6, 0xe231, 0xc0a4, 0x53fe, 0xcd6e, 0x36d3, 0x2169},
                    FY = {0x6658, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666,
                          0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666},
                    FI = {0xa0b0, 0x4a0e, 0x1b27, 0xc4ee, 0xe478, 0xad2f, 0x1806, 0x2f43,
                          0xd7a7, 0x3dfb, 0x99,   0x2b4d, 0xdf0b, 0x4fc1, 0x2480, 0x2b83};

static void f_set(Gf r, const Gf a) {
    int i;
    for (i = 0; i < 16; ++i) {
        r[i] = a[i];
    }
}

static void f_car(Gf o) {
    int i;
    Gl c;
    for (i = 0; i < 16; ++i) {
        o[i] += 1LL << 16;
        c = o[i] >> 16;
        o[(i + 1) * (i < 15)] += c - 1 + 37 * (c - 1) * (i == 15);
        o[i] -= c << 16;
    }
}

static void f_sel(Gf p, Gf q, int b) {
    Gl t, c = ~(Gl)(b - 1);
    int i;
    for (i = 0; i < 16; ++i) {
        t = c & (p[i] ^ q[i]);
        p[i] ^= t;
        q[i] ^= t;
    }
}

static void f_pack(u8 *o, const Gf n) {
    int i, j, b;
    Gf m, t;
    f_set(t, n);
    f_car(t);
    f_car(t);
    f_car(t);
    for (j = 0; j < 2; ++j) {
        m[0] = t[0] - 0xffed;
        for (i = 1; i < 15; ++i) {
            m[i] = t[i] - 0xffff - ((m[i - 1] >> 16) & 1);
            m[i - 1] &= 0xffff;
        }
        m[15] = t[15] - 0x7fff - ((m[14] >> 16) & 1);
        b = (int)((m[15] >> 16) & 1);
        m[14] &= 0xffff;
        f_sel(t, m, 1 - b);
    }
    for (i = 0; i < 16; ++i) {
        o[2 * i] = (u8)(t[i] & 0xff);
        o[2 * i + 1] = (u8)(t[i] >> 8);
    }
}

static int v32(const u8 *x, const u8 *y) {
    u32 d = 0;
    int i;
    for (i = 0; i < 32; ++i) {
        d |= x[i] ^ y[i];
    }
    return (int)(1 & ((d - 1) >> 8)) - 1;
}

static int f_neq(const Gf a, const Gf b) {
    u8 c[32], d[32];
    f_pack(c, a);
    f_pack(d, b);
    return v32(c, d);
}

static u8 f_par(const Gf a) {
    u8 d[32];
    f_pack(d, a);
    return d[0] & 1;
}

static void f_unpack(Gf o, const u8 *n) {
    int i;
    for (i = 0; i < 16; ++i) {
        o[i] = n[2 * i] + ((Gl)n[2 * i + 1] << 8);
    }
    o[15] &= 0x7fff;
}

static void f_add(Gf o, const Gf a, const Gf b) {
    int i;
    for (i = 0; i < 16; ++i) {
        o[i] = a[i] + b[i];
    }
}

static void f_sub(Gf o, const Gf a, const Gf b) {
    int i;
    for (i = 0; i < 16; ++i) {
        o[i] = a[i] - b[i];
    }
}

// every number fits in 32 bits, so one hardware multiplication each
static void f_mul(Gf o, const Gf a, const Gf b) {
    Gl t[31];
    int i, j, x[16], y[16];
    for (i = 0; i < 16; ++i) {
        x[i] = (int)a[i];
        y[i] = (int)b[i];
    }
    for (i = 0; i < 31; ++i) {
        t[i] = 0;
    }
    for (i = 0; i < 16; ++i) {
        for (j = 0; j < 16; ++j) {
            t[i + j] += (Gl)x[i] * y[j];
        }
    }
    for (i = 0; i < 15; ++i) {
        t[i] += 38 * t[i + 16];
    }
    for (i = 0; i < 16; ++i) {
        o[i] = t[i];
    }
    f_car(o);
    f_car(o);
}

static void f_inv(Gf o, const Gf i) {
    Gf c;
    int a;
    f_set(c, i);
    for (a = 253; a >= 0; --a) {
        f_mul(c, c, c);
        if (a != 2 && a != 4) {
            f_mul(c, c, i);
        }
    }
    f_set(o, c);
}

static void f_pow(Gf o, const Gf i) {
    Gf c;
    int a;
    f_set(c, i);
    for (a = 250; a >= 0; --a) {
        f_mul(c, c, c);
        if (a != 1) {
            f_mul(c, c, i);
        }
    }
    f_set(o, c);
}

static void x25519(u8 *q, const u8 *n, const u8 *p) {
    u8 z[32];
    Gf x, a, b, c, d, e, f;
    int i, r;
    memcpy(z, n, 32);
    z[31] = (u8)((n[31] & 127) | 64);
    z[0] &= 248;
    f_unpack(x, p);
    f_set(b, x);
    f_set(a, F1);
    f_set(c, F0);
    f_set(d, F1);
    for (i = 254; i >= 0; --i) {
        r = (z[i >> 3] >> (i & 7)) & 1;
        f_sel(a, b, r);
        f_sel(c, d, r);
        f_add(e, a, c);
        f_sub(a, a, c);
        f_add(c, b, d);
        f_sub(b, b, d);
        f_mul(d, e, e);
        f_mul(f, a, a);
        f_mul(a, c, a);
        f_mul(c, b, e);
        f_add(e, a, c);
        f_sub(a, a, c);
        f_mul(b, a, a);
        f_sub(c, d, f);
        f_mul(a, c, F121665);
        f_add(a, a, d);
        f_mul(c, c, a);
        f_mul(a, d, f);
        f_mul(d, b, x);
        f_mul(b, e, e);
        f_sel(a, b, r);
        f_sel(c, d, r);
    }
    f_inv(c, c);
    f_mul(a, a, c);
    f_pack(q, a);
}

static void p_add(Gf p[4], Gf q[4]) {
    Gf a, b, c, d, t, e, f, g, h;
    f_sub(a, p[1], p[0]);
    f_sub(t, q[1], q[0]);
    f_mul(a, a, t);
    f_add(b, p[0], p[1]);
    f_add(t, q[0], q[1]);
    f_mul(b, b, t);
    f_mul(c, p[3], q[3]);
    f_mul(c, c, FD2);
    f_mul(d, p[2], q[2]);
    f_add(d, d, d);
    f_sub(e, b, a);
    f_sub(f, d, c);
    f_add(g, d, c);
    f_add(h, b, a);
    f_mul(p[0], e, f);
    f_mul(p[1], h, g);
    f_mul(p[2], g, f);
    f_mul(p[3], e, h);
}

static void p_pack(u8 *r, Gf p[4]) {
    Gf tx, ty, zi;
    f_inv(zi, p[2]);
    f_mul(tx, p[0], zi);
    f_mul(ty, p[1], zi);
    f_pack(r, ty);
    r[31] ^= (u8)(f_par(tx) << 7);
}

static void p_mul(Gf p[4], Gf q[4], const u8 *s) {
    int i, k, b;
    f_set(p[0], F0);
    f_set(p[1], F1);
    f_set(p[2], F1);
    f_set(p[3], F0);
    for (i = 255; i >= 0; --i) {
        b = (s[i / 8] >> (i & 7)) & 1;
        for (k = 0; k < 4; ++k) {
            f_sel(p[k], q[k], b);
        }
        p_add(q, p);
        p_add(p, p);
        for (k = 0; k < 4; ++k) {
            f_sel(p[k], q[k], b);
        }
    }
}

static void p_base(Gf p[4], const u8 *s) {
    Gf q[4];
    f_set(q[0], FX);
    f_set(q[1], FY);
    f_set(q[2], F1);
    f_mul(q[3], FX, FY);
    p_mul(p, q, s);
}

static const Gl ED_L[32] = {0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58, 0xd6, 0x9c, 0xf7,
                            0xa2, 0xde, 0xf9, 0xde, 0x14, 0,    0,    0,    0,    0,    0,
                            0,    0,    0,    0,    0,    0,    0,    0,    0,    0x10};

static void mod_l(u8 *r, Gl x[64]) {
    Gl c;
    int i, j;
    for (i = 63; i >= 32; --i) {
        c = 0;
        for (j = i - 32; j < i - 12; ++j) {
            x[j] += c - 16 * x[i] * ED_L[j - (i - 32)];
            c = (x[j] + 128) >> 8;
            x[j] -= c << 8;
        }
        x[j] += c;
        x[i] = 0;
    }
    c = 0;
    for (j = 0; j < 32; ++j) {
        x[j] += c - (x[31] >> 4) * ED_L[j];
        c = x[j] >> 8;
        x[j] &= 255;
    }
    for (j = 0; j < 32; ++j) {
        x[j] -= c * ED_L[j];
    }
    for (i = 0; i < 32; ++i) {
        x[i + 1] += x[i] >> 8;
        r[i] = (u8)(x[i] & 255);
    }
}

static void reduce(u8 *r) {
    Gl x[64];
    int i;
    for (i = 0; i < 64; ++i) {
        x[i] = r[i];
    }
    for (i = 0; i < 64; ++i) {
        r[i] = 0;
    }
    mod_l(r, x);
}

static void h512(u8 *o, const u8 *a, u32 an, const u8 *b, u32 bn, const u8 *c, u32 cn) {
    mbedtls_sha512_context h;
    mbedtls_sha512_init(&h);
    mbedtls_sha512_starts(&h, 0);
    if (an) {
        mbedtls_sha512_update(&h, a, an);
    }
    if (bn) {
        mbedtls_sha512_update(&h, b, bn);
    }
    if (cn) {
        mbedtls_sha512_update(&h, c, cn);
    }
    mbedtls_sha512_finish(&h, o);
    mbedtls_sha512_free(&h);
}

static void ed_expand(u8 *d, const u8 *seed) {
    h512(d, seed, 32, NULL, 0, NULL, 0);
    d[0] &= 248;
    d[31] &= 127;
    d[31] |= 64;
}

static void ed_public(u8 *pk, const u8 *seed) {
    u8 d[64];
    Gf p[4];
    ed_expand(d, seed);
    p_base(p, d);
    p_pack(pk, p);
}

static void ed_sign(u8 *sg, const u8 *m, u32 n, const u8 *seed, const u8 *pk) {
    u8 d[64], h[64], r[64];
    Gl x[64];
    Gf p[4];
    int i, j;
    ed_expand(d, seed);
    h512(r, d + 32, 32, m, n, NULL, 0);
    reduce(r);
    p_base(p, r);
    p_pack(sg, p);
    h512(h, sg, 32, pk, 32, m, n);
    reduce(h);
    for (i = 0; i < 64; ++i) {
        x[i] = i < 32 ? r[i] : 0;
    }
    for (i = 0; i < 32; ++i) {
        for (j = 0; j < 32; ++j) {
            x[i + j] += (Gl)h[i] * d[j];
        }
    }
    mod_l(sg + 32, x);
}

static int p_unpack_neg(Gf r[4], const u8 *p) {
    Gf t, chk, num, den, den2, den4, den6;
    f_set(r[2], F1);
    f_unpack(r[1], p);
    f_mul(num, r[1], r[1]);
    f_mul(den, num, FD);
    f_sub(num, num, r[2]);
    f_add(den, r[2], den);
    f_mul(den2, den, den);
    f_mul(den4, den2, den2);
    f_mul(den6, den4, den2);
    f_mul(t, den6, num);
    f_mul(t, t, den);
    f_pow(t, t);
    f_mul(t, t, num);
    f_mul(t, t, den);
    f_mul(t, t, den);
    f_mul(r[0], t, den);
    f_mul(chk, r[0], r[0]);
    f_mul(chk, chk, den);
    if (f_neq(chk, num)) {
        f_mul(r[0], r[0], FI);
    }
    f_mul(chk, r[0], r[0]);
    f_mul(chk, chk, den);
    if (f_neq(chk, num)) {
        return 0;
    }
    if (f_par(r[0]) == (p[31] >> 7)) {
        f_sub(r[0], F0, r[0]);
    }
    f_mul(r[3], r[0], r[1]);
    return 1;
}

static int ed_verify(const u8 *sg, const u8 *m, u32 n, const u8 *pk) {
    u8 t[32], h[64];
    Gf p[4], q[4];
    int i;
    for (i = 31; i >= 0 && sg[32 + i] == ED_L[i]; --i) {
    }
    if (i < 0 || sg[32 + i] > ED_L[i] || !p_unpack_neg(q, pk)) {
        return 0;
    }
    h512(h, sg, 32, pk, 32, m, n);
    reduce(h);
    p_mul(p, q, h);
    p_base(q, sg + 32);
    p_add(p, q);
    p_pack(t, p);
    return !v32(sg, t);
}
