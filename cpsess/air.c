// The CarPlay session: the iPhone connects to port 7000 and speaks RTSP with property lists.
//
// Part of cplive.c. Order: /info, pairing (SRP with the fixed code of CarPlay, then Ed25519), an encrypted channel,
// /auth-setup (the Apple chip once more), SETUP, RECORD, and the video on a connection of its own. We offer a screen
// with touch, and sound (sound.c). Learned from EntryNav2-CarPlay and DiPlay (both GPL-3.0). The report names requests
// and field names, never what the iPhone says about itself.
//
// Based on EntryNav2-CarPlay, Copyright (c) 2026 Oğuz Karcan (GPL-3.0-or-later), and DiPlay, Copyright (c) DiPlay
// contributors (GPL-3.0); written anew in C and changed for this unit in 2026.
// Copyright (c) 2026 ewblom. Licence: GPL-3.0, see the file LICENSE. Sources of others: THIRD_PARTY_NOTICES.md.

#define PORT_CTL    7000u
#define PORT_EVENT  7002u
#define PORT_TIMING 7010u
#define PORT_SCREEN 7100u
#define WIDTH       800u
#define HEIGHT      480u
// how large a picture we ask for. The screen itself is always WIDTH x HEIGHT
static u32 picture_w = WIDTH, picture_h = HEIGHT;
#define CTLS 4

enum {
    K_NONE,
    K_CTL,
    K_EVENT,
    K_SCREEN
};

typedef struct {
    u8 rk[32], wk[32];
    unsigned long long rc, wc;
    u8 on;
    u32 n;
    u8 *in;
} Cipher;

// one control connection
typedef struct {
    int t;
    Cipher c;
    u8 pv, verified;
    u8 own_pub[32], peer_pub[32], shared[32], ek[32];
    u32 n;
    u8 *in;
} Ctl;

static Ctl controls[CTLS];
static u8 control_raw[CTLS + 1][66000], control_input[CTLS + 1][66000];

static struct {
    Cipher c;
    int t;
    u32 n, cseq, sent, answers, refused;
} event_channel;

// airplay.bin holds seed and phone
static struct {
    u8 seed[32], pub[32], phone[4][32];
    u32 phones;
    char id[37];
    u8 fresh;
} own_identity;

static struct {
    u8 shared[32], peer_mac[6], peer_ip[16], have_shared, setup, record, keyed, closed;
    u32 timing_port, timing_sent, timing_got, last_timing, requests, t_connect, t_active, t_verified, t_setup;
} airplay;

static struct {
    int t;
    u8 key[32], hdr[128], ended, *to;
    u32 hn, len, got, frames, configs, other, first, last, bytes, big, decrypt_us, t_end, no_room;
    unsigned long long nonce;
} video;

static u8 *video_memory; // memory for the pictures
// In live.c. Where the content of n bytes goes, NULL = no room
static u8 *take_room(u32 n);
static void take_done(u8 *p, u32 n); // it is there, video.hdr is its header
static int sound_open(u32 type, u32 format, int media, unsigned long long id, const u8 *key);
static void sound_close(u32 type), sound_duck(int on);
static u32 sound_rate(u32 format), sound_channels(u32 format);
static int sound_udp(u32 port, const u8 *p, u32 n), sound_feedback(void),
    mic_want(u32 rate, u32 ch, u32 frames, u32 port, int call, const u8 *key);
// live.c: 1 = CarPlay on the screen, 0 = the car's own menu; the user tapped the car in CarPlay
static void live_show(int on), live_car(void);
static u32 live_fps(void);
#include "icon.h"
#define PORT_SOUND     7020u // 7020 and 7021 the samples, 7030 and 7031 control
#define PORT_SOUND_CTL 7030u
// what the clock of the iPhone is ahead of ours, in 1 / 2^32 seconds
static unsigned long long clock_off;
static u32 clock_best;
static u32 line_count;

static int line_ok(void) {
    return ++line_count <= 160;
}

// ---- small helpers --------------------------------------------------------------------------------------------------
static u32 le(const u8 *p, u32 n) {
    u32 v = 0;
    while (n--) {
        v = v << 8 | p[n];
    }
    return v;
}

static u32 hex(u32 c) {
    return c <= '9' ? c - '0' : (c | 32) - 'a' + 10;
}

static void hkdf(const u8 *ikm, u32 n, const char *salt, const char *info, u8 *out) {
    mbedtls_hkdf(mbedtls_md_info_from_type(MBEDTLS_MD_SHA512), (const u8 *)salt, strlen(salt), ikm, n, (const u8 *)info,
                 strlen(info), out, 32);
}

static mbedtls_chachapoly_context cipher_context;

static void label_nonce(const char *s, u8 *n) {
    memset(n, 0, 12);
    memcpy(n + 4, s, 8);
}

static void count_nonce(unsigned long long c, u8 *n) {
    u32 i;
    memset(n, 0, 12);
    for (i = 0; i < 8; ++i) {
        n[4 + i] = (u8)(c >> 8 * i);
    }
}

static int seal(const u8 *key, const u8 *nonce, const u8 *aad, u32 an, const u8 *in, u32 n, u8 *out) {
    return !mbedtls_chachapoly_setkey(&cipher_context, key) &&
           !mbedtls_chachapoly_encrypt_and_tag(&cipher_context, n, nonce, aad, an, in, out, out + n);
}

static int unseal(const u8 *key, const u8 *nonce, const u8 *aad, u32 an, const u8 *in, u32 n, u8 *out) {
    return n >= 16 && !mbedtls_chachapoly_setkey(&cipher_context, key) &&
           !mbedtls_chachapoly_auth_decrypt(&cipher_context, n - 16, nonce, aad, an, in + n - 16, in, out);
}

static int rnd(u8 *p, u32 n) {
    return !mbedtls_ctr_drbg_random(&rng, p, n);
}

// ---- the encrypted channel: 2 bytes length, at most 1024 bytes, 16 bytes check --------------------------------------
static void cipher_start(Cipher *c, u8 *in, const u8 *shared, const char *salt, const char *read, const char *write) {
    memset(c, 0, sizeof *c);
    c->in = in;
    hkdf(shared, 32, salt, read, c->rk);
    hkdf(shared, 32, salt, write, c->wk);
    c->on = 1;
}

static int cipher_send(Cipher *c, int t, const u8 *p, u32 n) {
    static u8 f[2 + 1024 + 16];
    u8 nonce[12];
    u32 k;
    while (n) {
        k = n > 1024 ? 1024 : n;
        f[0] = (u8)k;
        f[1] = (u8)(k >> 8);
        count_nonce(c->wc++, nonce);
        if (!seal(c->wk, nonce, f, 2, p, k, f + 2) || !tcp_write(t, f, k + 18)) {
            return 0;
        }
        p += k;
        n -= k;
    }
    return 1;
}

// Appends what it can open to `out`. 0 = damaged
static int cipher_take(Cipher *c, const u8 *p, u32 n, u8 *out, u32 *on, u32 max) {
    u32 at = 0, k;
    u8 nonce[12];
    if (n > 66000 - c->n) {
        return 0;
    }
    memcpy(c->in + c->n, p, n);
    c->n += n;
    while (c->n - at >= 2 && c->n - at >= (k = le16(c->in + at)) + 18) {
        if (k > max - *on) {
            return 0;
        }
        count_nonce(c->rc++, nonce);
        if (!unseal(c->rk, nonce, c->in + at, 2, c->in + at + 2, k + 16, out + *on)) {
            return 0;
        }
        *on += k;
        at += k + 18;
    }
    memmove(c->in, c->in + at, c->n - at);
    c->n -= at;
    return 1;
}

// ---- pairing messages: number, length, value; a value over 255 bytes comes in pieces --------------------------------
static u32 tlv_get(const u8 *p, u32 n, u32 tag, u8 *out, u32 max) {
    u32 k, got = 0, on = 0;
    while (n >= 2 && (k = p[1]) + 2 <= n) {
        if (p[0] == tag) {
            if (k > max - got) {
                return 0;
            }
            memcpy(out + got, p + 2, k);
            got += k;
            on = 1;
            if (k < 255) {
                return got;
            }
        } else if (on) {
            return got;
        }
        p += k + 2;
        n -= k + 2;
    }
    return got;
}

static u32 tlv_put(u8 *to, u32 tag, const u8 *d, u32 n) {
    u32 at = 0, k;
    do {
        k = n > 255 ? 255 : n;
        to[at] = (u8)tag;
        to[at + 1] = (u8)k;
        memcpy(to + at + 2, d, k);
        at += k + 2;
        d += k;
        n -= k;
    } while (n);
    return at;
}

static u32 tlv_state(u8 *to, u8 s) {
    return tlv_put(to, 6, &s, 1);
}

static u32 tlv_error(u8 *to, u8 s) {
    u32 n = tlv_state(to, s);
    u8 two = 2;
    if (line_ok()) {
        rpt_s("  pairing refused by us at message ");
        rpt_u(s);
        rpt_nl();
    }
    return n + tlv_put(to + n, 7, &two, 1);
}

// SRP-6a with the 3072-bit group of RFC 5054, SHA-512, user "Pair-Setup". 3939 is the same in every CarPlay device:
// this step proves nothing, it only agrees on a key. What counts is the signature of the Apple chip.
static struct {
    mbedtls_mpi N, g, v, b, B, x, y, z;
    u8 salt[16], key[64], pub_b[384];
    u8 stage, ready;
} srp;

// the group is 2^3072 - 2^3008 - 1 + 2^64 * (floor(2^2942 * pi) + 1690314)
static void srp_prime(u8 *p) {
    static const char PRIME_HEX[] =
        "FFFFFFFFFFFFFFFFC90FDAA22168C234C4C6628B80DC1CD129024E088A67CC74020BBEA63B139B22514A08798E3404DDEF9519B3CD3A431B302B0A6DF25F14374FE1356D6D51C245E485B576625E7EC6F44C42E9A637ED6B0BFF5CB6F406B7EDEE386BFB5A899FA5AE9F24117C4B1FE649286651ECE45B3DC2007CB8A163BF0598DA48361C55D39A69163FA8FD24CF5F83655D23DCA3AD961C62F356208552BB9ED529077096966D670C354E4ABC9804F1746C08CA18217C32905E462E36CE3BE39E772C180E86039B2783A2EC07A28FB5C55DF06F4C52C9DE2BCBF6955817183995497CEA956AE515D2261898FA051015728E5A8AAAC42DAD33170D04507A33A85521ABDF1CBA64ECFB850458DBEF0A8AEA71575D060C7DB3970F85A6E1E4C7ABF5AE8CDB0933D71E8C94E04A25619DCEE3D2261AD2EE6BF12FFA06D98A0864D87602733EC86A64521F2B18177B200CBBE117577A615D6C770988C0BAD946E208E24FA074E5AB3143DB5BFCE0FD108E4B82D120A93AD2CAFFFFFFFFFFFFFFFF";
    u32 i;
    for (i = 0; i < 384; ++i) {
        p[i] = (u8)(hex((u8)PRIME_HEX[2 * i]) << 4 | hex((u8)PRIME_HEX[2 * i + 1]));
    }
}

static int srp_begin(void) {
    static const u8 FIVE[1] = {5};
    static u8 n[384], pad[384];
    u8 h[64], r[32];
    int e;
    if (!srp.ready) {
        mbedtls_mpi_init(&srp.N);
        mbedtls_mpi_init(&srp.g);
        mbedtls_mpi_init(&srp.v);
        mbedtls_mpi_init(&srp.b);
        mbedtls_mpi_init(&srp.B);
        mbedtls_mpi_init(&srp.x);
        mbedtls_mpi_init(&srp.y);
        mbedtls_mpi_init(&srp.z);
        srp.ready = 1;
    }
    srp_prime(n);
    memset(pad, 0, 384);
    pad[383] = 5;
    if (!rnd(srp.salt, 16) || !rnd(r, 32)) {
        return 0;
    }
    h512(h, (const u8 *)"Pair-Setup:3939", 15, NULL, 0, NULL, 0);
    h512(h, srp.salt, 16, h, 64, NULL, 0);
    e = mbedtls_mpi_read_binary(&srp.N, n, 384);
    e |= mbedtls_mpi_read_binary(&srp.g, FIVE, 1);
    e |= mbedtls_mpi_read_binary(&srp.b, r, 32);
    e |= mbedtls_mpi_read_binary(&srp.x, h, 64);
    // k
    h512(h, n, 384, pad, 384, NULL, 0);
    e |= mbedtls_mpi_read_binary(&srp.y, h, 64);
    if (e || mbedtls_mpi_exp_mod(&srp.v, &srp.g, &srp.x, &srp.N, NULL) ||
        mbedtls_mpi_exp_mod(&srp.z, &srp.g, &srp.b, &srp.N, NULL) || mbedtls_mpi_mul_mpi(&srp.y, &srp.y, &srp.v) ||
        mbedtls_mpi_add_mpi(&srp.y, &srp.y, &srp.z) || mbedtls_mpi_mod_mpi(&srp.B, &srp.y, &srp.N)) {
        return 0;
    }
    return !mbedtls_mpi_write_binary(&srp.B, srp.pub_b, 384);
}

static int srp_check(const u8 *a, u32 an, const u8 *proof, u8 *m2) {
    static u8 pa[384], s[384], n[384];
    static mbedtls_sha512_context c;
    static const u8 FIVE = 5;
    u8 h[64], g[64], u[64], m1[64];
    u32 i, k, d = 0;
    if (!an || an > 384) {
        return 0;
    }
    memset(pa, 0, 384);
    memcpy(pa + 384 - an, a, an);
    if (mbedtls_mpi_read_binary(&srp.x, pa, 384) || mbedtls_mpi_mod_mpi(&srp.x, &srp.x, &srp.N) ||
        !mbedtls_mpi_cmp_int(&srp.x, 0)) {
        return 0;
    }
    h512(u, pa, 384, srp.pub_b, 384, NULL, 0);
    if (mbedtls_mpi_read_binary(&srp.y, u, 64) || mbedtls_mpi_exp_mod(&srp.z, &srp.v, &srp.y, &srp.N, NULL) ||
        mbedtls_mpi_mul_mpi(&srp.z, &srp.z, &srp.x) || mbedtls_mpi_mod_mpi(&srp.z, &srp.z, &srp.N) ||
        mbedtls_mpi_exp_mod(&srp.y, &srp.z, &srp.b, &srp.N, NULL)) {
        return 0;
    }
    k = mbedtls_mpi_size(&srp.y);
    if (!k || mbedtls_mpi_write_binary(&srp.y, s, k)) {
        return 0;
    }
    h512(srp.key, s, k, NULL, 0, NULL, 0); // the shared number in its shortest form
    srp_prime(n);
    h512(h, n, 384, NULL, 0, NULL, 0);
    h512(g, &FIVE, 1, NULL, 0, NULL, 0);
    for (i = 0; i < 64; ++i) {
        h[i] ^= g[i];
    }
    h512(g, (const u8 *)"Pair-Setup", 10, NULL, 0, NULL, 0);
    mbedtls_sha512_init(&c);
    mbedtls_sha512_starts(&c, 0);
    mbedtls_sha512_update(&c, h, 64);
    mbedtls_sha512_update(&c, g, 64);
    mbedtls_sha512_update(&c, srp.salt, 16);
    mbedtls_sha512_update(&c, pa, 384);
    mbedtls_sha512_update(&c, srp.pub_b, 384);
    mbedtls_sha512_update(&c, srp.key, 64);
    mbedtls_sha512_finish(&c, m1);
    for (i = 0; i < 64; ++i) {
        d |= m1[i] ^ proof[i];
    }
    if (d) {
        return 0;
    }
    h512(m2, pa, 384, m1, 64, srp.key, 64);
    return 1;
}

static u8 text_buffer[2048], sign_buffer[1024];

static u32 pair_setup(const u8 *p, u32 n, u8 *out) {
    u8 st = 0, two[64], key[32], nonce[12], id[64], ltpk[32], sg[64];
    u32 k, m, idn;
    static u8 a[400], msg[200];
    u32 t0 = GetTickCount();
    tlv_get(p, n, 6, &st, 1);
    if (st == 1) {
        srp.stage = 0;
        if (!srp_begin()) {
            return tlv_error(out, 2);
        }
        k = tlv_state(out, 2);
        k += tlv_put(out + k, 3, srp.pub_b, 384);
        k += tlv_put(out + k, 2, srp.salt, 16);
        srp.stage = 3;
        rpt_s("  pairing: our number is ready, ");
        rpt_u(GetTickCount() - t0);
        rpt_s(" ms");
        rpt_nl();
        return k;
    }
    if (st == 3) {
        m = tlv_get(p, n, 3, a, sizeof a);
        if (srp.stage != 3 || tlv_get(p, n, 4, two, 64) != 64 || !srp_check(a, m, two, msg)) {
            srp.stage = 0;
            return tlv_error(out, 4);
        }
        srp.stage = 5;
        k = tlv_state(out, 4);
        rpt_s("  pairing: the iPhone's proof is right, ");
        rpt_u(GetTickCount() - t0);
        rpt_s(" ms");
        rpt_nl();
        return k + tlv_put(out + k, 4, msg, 64);
    }
    if (st == 5 && srp.stage == 5) {
        srp.stage = 0;
        hkdf(srp.key, 64, "Pair-Setup-Encrypt-Salt", "Pair-Setup-Encrypt-Info", key);
        label_nonce("PS-Msg05", nonce);
        m = tlv_get(p, n, 5, text_buffer, sizeof text_buffer);
        if (!unseal(key, nonce, NULL, 0, text_buffer, m, sign_buffer)) {
            return tlv_error(out, 6);
        }
        m -= 16;
        idn = tlv_get(sign_buffer, m, 1, id, 64);
        if (!idn || tlv_get(sign_buffer, m, 3, ltpk, 32) != 32 || tlv_get(sign_buffer, m, 10, sg, 64) != 64) {
            return tlv_error(out, 6);
        }
        hkdf(srp.key, 64, "Pair-Setup-Controller-Sign-Salt", "Pair-Setup-Controller-Sign-Info", msg);
        memcpy(msg + 32, id, idn);
        memcpy(msg + 32 + idn, ltpk, 32);
        if (!ed_verify(sg, msg, 64 + idn, ltpk)) {
            return tlv_error(out, 6);
        }
        for (k = 0; k < own_identity.phones && memcmp(own_identity.phone[k], ltpk, 32); ++k) {
        }
        if (k == own_identity.phones) {
            if (own_identity.phones == 4) {
                memmove(own_identity.phone[0], own_identity.phone[1], 96);
                own_identity.phones = 3;
            }
            memcpy(own_identity.phone[own_identity.phones++], ltpk, 32);
            own_identity.fresh = 1;
        }
        hkdf(srp.key, 64, "Pair-Setup-Accessory-Sign-Salt", "Pair-Setup-Accessory-Sign-Info", msg);
        memcpy(msg + 32, own_identity.id, 36);
        memcpy(msg + 68, own_identity.pub, 32);
        ed_sign(sg, msg, 100, own_identity.seed, own_identity.pub);
        k = tlv_put(sign_buffer, 1, (const u8 *)own_identity.id, 36);
        k += tlv_put(sign_buffer + k, 3, own_identity.pub, 32);
        k += tlv_put(sign_buffer + k, 10, sg, 64);
        label_nonce("PS-Msg06", nonce);
        if (!seal(key, nonce, NULL, 0, sign_buffer, k, text_buffer)) {
            return tlv_error(out, 6);
        }
        m = tlv_state(out, 6);
        rpt_s("  PAIRED for CarPlay, ");
        rpt_u(GetTickCount() - t0);
        rpt_s(" ms");
        rpt_nl();
        return m + tlv_put(out + m, 5, text_buffer, k + 16);
    }
    return tlv_error(out, (u8)(st + 1));
}

static u32 pair_verify(Ctl *c, const u8 *p, u32 n, u8 *out) {
    static const u8 NINE[32] = {9};
    static u8 msg[200];
    u8 st = 0, sec[32], nonce[12], sg[64], id[64];
    u32 k, m, idn, i, t0 = GetTickCount();
    tlv_get(p, n, 6, &st, 1);
    if (st == 1) {
        c->pv = 0;
        if (tlv_get(p, n, 3, c->peer_pub, 32) != 32 || !rnd(sec, 32)) {
            return tlv_error(out, 2);
        }
        x25519(c->own_pub, sec, NINE);
        x25519(c->shared, sec, c->peer_pub);
        for (i = k = 0; i < 32; ++i) {
            k |= c->shared[i];
        }
        if (!k) {
            return tlv_error(out, 2);
        }
        hkdf(c->shared, 32, "Pair-Verify-Encrypt-Salt", "Pair-Verify-Encrypt-Info", c->ek);
        memcpy(msg, c->own_pub, 32);
        memcpy(msg + 32, own_identity.id, 36);
        memcpy(msg + 68, c->peer_pub, 32);
        ed_sign(sg, msg, 100, own_identity.seed, own_identity.pub);
        k = tlv_put(sign_buffer, 1, (const u8 *)own_identity.id, 36);
        k += tlv_put(sign_buffer + k, 10, sg, 64);
        label_nonce("PV-Msg02", nonce);
        if (!seal(c->ek, nonce, NULL, 0, sign_buffer, k, text_buffer)) {
            return tlv_error(out, 2);
        }
        m = tlv_state(out, 2);
        m += tlv_put(out + m, 3, c->own_pub, 32);
        m += tlv_put(out + m, 5, text_buffer, k + 16);
        c->pv = 3;
        rpt_s("  key exchange, ");
        rpt_u(GetTickCount() - t0);
        rpt_s(" ms");
        rpt_nl();
        return m;
    }
    if (st == 3 && c->pv == 3) {
        c->pv = 0;
        m = tlv_get(p, n, 5, text_buffer, sizeof text_buffer);
        label_nonce("PV-Msg03", nonce);
        if (!unseal(c->ek, nonce, NULL, 0, text_buffer, m, sign_buffer)) {
            return tlv_error(out, 4);
        }
        m -= 16;
        idn = tlv_get(sign_buffer, m, 1, id, 64);
        if (!idn || tlv_get(sign_buffer, m, 10, sg, 64) != 64) {
            return tlv_error(out, 4);
        }
        memcpy(msg, c->peer_pub, 32);
        memcpy(msg + 32, id, idn);
        memcpy(msg + 32 + idn, c->own_pub, 32);
        for (i = 0; i < own_identity.phones && !ed_verify(sg, msg, 64 + idn, own_identity.phone[i]); ++i) {
        }
        if (i == own_identity.phones) {
            rpt_s("  this iPhone is not paired with us yet");
            rpt_nl();
            return tlv_error(out, 4);
        }
        c->verified = 1;
        memcpy(airplay.shared, c->shared, 32);
        airplay.have_shared = 1;
        if (!airplay.t_verified) {
            airplay.t_verified = GetTickCount();
        }
        rpt_s("  VERIFIED, ");
        rpt_u(GetTickCount() - t0);
        rpt_s(" ms");
        rpt_nl();
        return tlv_state(out, 4);
    }
    return tlv_error(out, (u8)(st + 1));
}

// The Apple chip signs again: this time the two keys of an exchange, so that the signature belongs to this connection.
static u32 auth_setup(const u8 *p, u32 n, u8 *out) {
    static const u8 NINE[32] = {9};
    u8 sec[32], pub[32], sh[32], d[20], k1[20], k2[20], block[16], t[64];
    size_t off = 0;
    u32 m;
    mbedtls_aes_context a;
    int e;
    if (n != 33 || p[0] != 1 || !rnd(sec, 32)) {
        return 0;
    }
    x25519(pub, sec, NINE);
    x25519(sh, sec, p + 1);
    memcpy(t, "AES-KEY", 7);
    memcpy(t + 7, sh, 32);
    mbedtls_sha1(t, 39, k1);
    memcpy(t, "AES-IV", 6);
    memcpy(t + 6, sh, 32);
    mbedtls_sha1(t, 38, k2);
    memcpy(t, pub, 32);
    memcpy(t + 32, p + 1, 32);
    mbedtls_sha1(t, 64, d);
    if (!(m = chip_sign(d))) {
        return 0;
    }
    memcpy(out, pub, 32);
    put32(out + 32, cert_length);
    memcpy(out + 36, cert, cert_length);
    put32(out + 36 + cert_length, m);
    mbedtls_aes_init(&a);
    e = mbedtls_aes_setkey_enc(&a, k1, 128);
    memset(block, 0, 16);
    if (!e) {
        e = mbedtls_aes_crypt_ctr(&a, m, &off, k2, block, signature, out + 40 + cert_length);
    }
    mbedtls_aes_free(&a);
    return e ? 0 : 40 + cert_length + m;
}

// ---- what we are: /info ---------------------------------------------------------------------------------------------
static u32 touch_descriptor(u8 *d) {
    static const u8 HEAD[6] = {5, 0x0D, 9, 4, 0xA1, 1};
    const u8 FINGER[] = {5,
                         0x0D,
                         9,
                         0x22,
                         0xA1,
                         2,
                         9,
                         0x38,
                         0x75,
                         8,
                         0x95,
                         1,
                         0x81,
                         2,
                         0x15,
                         0,
                         0x25,
                         1,
                         9,
                         0x33,
                         0x75,
                         1,
                         0x95,
                         1,
                         0x81,
                         2,
                         0x95,
                         7,
                         0x81,
                         3,
                         5,
                         1,
                         0x26,
                         (u8)picture_w,
                         (u8)(picture_w >> 8),
                         9,
                         0x30,
                         0x75,
                         16,
                         0x95,
                         1,
                         0x81,
                         2,
                         0x26,
                         (u8)picture_h,
                         (u8)(picture_h >> 8),
                         9,
                         0x31,
                         0x81,
                         2,
                         0xC0};
    u32 n = 0;
    memcpy(d, HEAD, 6);
    n = 6;
    memcpy(d + n, FINGER, sizeof FINGER);
    n += sizeof FINGER;
    memcpy(d + n, FINGER, sizeof FINGER);
    n += sizeof FINGER;
    d[n++] = 0xC0;
    return n;
}

#define TOUCH_ID "2a2a2a2a"
// The buttons on the steering wheel. Each report is one byte: the place in the list, and 0 when the button is released.
#define MEDIA_ID "2a2a2a2b"
#define PHONE_ID "2a2a2a2c"

enum {
    MEDIA_PLAY = 1,
    MEDIA_PAUSE = 2,
    MEDIA_NEXT = 4,
    MEDIA_PREVIOUS = 5,
    PHONE_HOOK = 1,
    PHONE_FLASH = 2,
    PHONE_DROP = 3
};

// play, pause, both, next, previous
static const u8 MEDIA_DESCRIPTOR[] = {5,    0x0C, 9,    1, 0xA1, 1, 0x15, 0,    0x25, 5,    9, 0,    9, 0xB0, 9,
                                      0xB1, 9,    0xCD, 9, 0xB5, 9, 0xB6, 0x75, 8,    0x95, 1, 0x81, 0, 0xC0};
// hook switch, flash, drop
static const u8 PHONE_DESCRIPTOR[] = {5,    0x0B, 9,    7, 0xA1, 1,    0x15, 0,    0x25, 3,    9, 0,   9,
                                      0x20, 9,    0x21, 9, 0x26, 0x75, 8,    0x95, 1,    0x81, 0, 0xC0};
// 1 = a call was answered: then the button ends it; 1 = there is one, perhaps it only rings
static u32 call_on, call_there, phone_press; // the last: presses since the call changed
#define DISPLAY_ID "b7e6c5a0-1111-4000-8000-000000000001"

// Only plain samples, so nothing has to be decoded. The same list as the public BMW project uses with the speakers of
// the car (44.1 kHz, no 8 and 16 kHz for speech). Without "telephony", "speechRecognition" and the microphone formats
// the iPhone never opens a sound stream. The microphone behind the input formats: mic.c.
static void info_sound(i32 r) {
    static const struct {
        u32 type;
        const char *use;
        u32 formats, input;
    } FILE_NAMES[] = {{100, "compatibility", 0xFFC, 0x554},
                      {101, "compatibility", 0xFFC, 0},
                      {100, "default", 0xFC0, 0x554},
                      {100, "alert", 0xFC0, 0},
                      {100, "media", 0xFFC, 0},
                      {100, "telephony", 0x554, 0x554},
                      {100, "speechRecognition", 0x554, 0x554},
                      {101, "default", 0xFC0, 0}};

    static const struct {
        u32 type;
        const char *use;
    } KINDS[] = {{100, NULL},    {100, "default"}, {100, "media"},   {100, "telephony"}, {100, "speechRecognition"},
                 {100, "alert"}, {101, NULL},      {101, "default"}, {102, "default"}};

    i32 a = p_array(r, "audioLatencies"), d;
    u32 i;
    for (i = 0; i < sizeof KINDS / sizeof *KINDS; ++i) {
        d = p_dict(a, NULL);
        p_int(d, "type", KINDS[i].type);
        p_int(d, "inputLatencyMicros", 0);
        p_int(d, "outputLatencyMicros", 0);
        if (KINDS[i].use) {
            p_text(d, "audioType", KINDS[i].use);
        }
    }
    a = p_array(r, "audioFormats");
    for (i = 0; i < sizeof FILE_NAMES / sizeof *FILE_NAMES; ++i) {
        d = p_dict(a, NULL);
        p_int(d, "type", FILE_NAMES[i].type);
        p_text(d, "audioType", FILE_NAMES[i].use);
        p_int(d, "audioOutputFormats", FILE_NAMES[i].formats);
        if (FILE_NAMES[i].input) {
            p_int(d, "audioInputFormats", FILE_NAMES[i].input);
        }
    }
}

#define SOUND_BITS 0ULL
#define NO_MAC     "02:00:00:00:00:02"

static void rect(i32 d) {
    p_int(d, "widthPixels", picture_w);
    p_int(d, "heightPixels", picture_h);
    p_int(d, "originXPixels", 0);
    p_int(d, "originYPixels", 0);
}

static void hid_device(i32 a, const char *id, const char *name, const u8 *desc, u32 n) {
    i32 d = p_dict(a, NULL);
    p_int(d, "hidProductID", 1);
    p_int(d, "hidVendorID", 2);
    p_int(d, "hidCountryCode", 0);
    p_text(d, "uuid", id);
    p_text(d, "name", name);
    p_text(d, "displayUUID", DISPLAY_ID);
    p_data(d, "hidDescriptor", desc, n);
}

static void car_icon(i32 a, u32 size, const u8 *png, u32 n) {
    i32 d = p_dict(a, NULL);
    p_data(d, "imageData", png, n);
    p_int(d, "widthPixels", size);
    p_int(d, "heightPixels", size);
    p_bool(d, "prerendered", 1);
}

static u32 info(u8 *to, u32 max) {
    static u8 desc[128];
    i32 r = p_root(), a, d, x;
    u32 i;
    p_text(r, "sourceVersion", "950.7.1");
    p_int(r, "features", 0x615653aee2ULL & ~SOUND_BITS);
    p_int(r, "statusFlags", 4);
    p_text(r, "model", "HeadUnit1");
    p_text(r, "manufacturer", "DIY");
    p_text(r, "deviceID", NO_MAC);
    a = p_array(r, "bluetoothIDs");
    p_text(a, NULL, NO_MAC);
    p_text(r, "name", "Car");
    // the way back to the car's own menu
    p_bool(r, "oemIconVisible", 1);
    p_text(r, "oemIconLabel", "Car");
    a = p_array(r, "oemIcons");
    car_icon(a, 120, CAR_120, sizeof CAR_120);
    car_icon(a, 180, CAR_180, sizeof CAR_180);
    car_icon(a, 256, CAR_256, sizeof CAR_256);
    p_bool(r, "rightHandDrive", 0);
    p_bool(r, "keepAliveLowPower", 0);
    p_bool(r, "keepAliveSendStatsAsBody", 0);
    d = p_dict(r, "modes");
    a = p_array(d, "resources");
    for (i = 1; i <= 2; ++i) {
        x = p_dict(a, NULL);
        p_int(x, "resourceID", i);
        p_int(x, "transferType", 1);
        p_int(x, "transferPriority", 100);
        p_int(x, "takeConstraint", 100);
        p_int(x, "borrowConstraint", 100);
        p_int(x, "unborrowConstraint", 100);
    }
    a = p_array(d, "appStates");
    x = p_dict(a, NULL);
    p_int(x, "appStateID", 2);
    p_bool(x, "state", 0);
    x = p_dict(a, NULL);
    p_int(x, "appStateID", 1);
    p_int(x, "speechMode", ~0ULL);
    x = p_dict(a, NULL);
    p_int(x, "appStateID", 3);
    p_bool(x, "state", 0);
    info_sound(r);
    a = p_array(r, "extendedFeatures");
    p_text(a, NULL, "vocoderInfo");
    p_text(a, NULL, "enhancedRequestCarUI");
    a = p_array(r, "displays");
    d = p_dict(a, NULL);
    p_text(d, "uuid", DISPLAY_ID);
    p_int(d, "type", 110);
    p_int(d, "maxFPS", live_fps());
    p_int(d, "widthPixels", picture_w);
    p_int(d, "heightPixels", picture_h);
    p_int(d, "widthPhysical", 154);
    p_int(d, "heightPhysical", 92);
    p_int(d, "features", 8);
    p_int(d, "primaryInputDevice", 1);
    p_int(d, "uiAppearanceMode", 0);
    p_int(d, "uiAppearanceSetting", 0);
    p_int(d, "mapAppearanceMode", 0);
    p_int(d, "mapAppearanceSetting", 0);
    a = p_array(d, "viewAreas");
    x = p_dict(a, NULL);
    rect(x);
    x = p_dict(x, "safeArea");
    rect(x);
    p_bool(x, "drawUIOutsideSafeArea", 1);
    p_int(d, "initialViewArea", 0);
    a = p_array(r, "hidDevices");
    hid_device(a, TOUCH_ID, "Car Touchscreen", desc, touch_descriptor(desc));
    hid_device(a, MEDIA_ID, "Car Media", MEDIA_DESCRIPTOR, sizeof MEDIA_DESCRIPTOR);
    hid_device(a, PHONE_ID, "Car Telephony", PHONE_DESCRIPTOR, sizeof PHONE_DESCRIPTOR);
    return p_write(to, max);
}

// ---- requests -------------------------------------------------------------------------------------------------------
typedef struct {
    const char *method, *path, *proto;
    char cseq[16];
    const u8 *body;
    u32 n;
} Req;

#define PLIST "application/x-apple-binary-plist"
static u8 body_buffer[16384], wire_buffer[17000]; // /info holds three pictures

static u32 digits(char *t, u32 v) {
    char r[12];
    u32 n = 0, i;
    do {
        r[n++] = (char)('0' + v % 10);
    } while (v /= 10);
    for (i = 0; i < n; ++i) {
        t[i] = r[n - 1 - i];
    }
    t[n] = 0;
    return n;
}

static u32 add(u8 *to, u32 at, const char *s) {
    u32 n = strlen(s);
    memcpy(to + at, s, n);
    return at + n;
}

static u32 response(const Req *q, u32 status, const char *type, u32 n) {
    char d[12];
    u32 k = add(wire_buffer, 0, q->proto);
    k = add(wire_buffer, k,
            status == 200   ? " 200 OK\r\n"
            : status == 403 ? " 403 Forbidden\r\n"
            : status == 400 ? " 400 Bad Request\r\n"
                            : " 500 Internal Server Error\r\n");
    if (type) {
        k = add(wire_buffer, k, "Content-Type: ");
        k = add(wire_buffer, k, type);
        k = add(wire_buffer, k, "\r\n");
    }
    if (q->cseq[0]) {
        k = add(wire_buffer, k, "CSeq: ");
        k = add(wire_buffer, k, q->cseq);
        k = add(wire_buffer, k, "\r\n");
    }
    k = add(wire_buffer, k, "Content-Length: ");
    digits(d, n);
    k = add(wire_buffer, k, d);
    k = add(wire_buffer, k, "\r\n\r\n");
    memcpy(wire_buffer + k, body_buffer, n);
    return k + n;
}

static void decimal(unsigned long long v, char *t) {
    char r[24];
    u32 n = 0, i;
    do {
        r[n++] = (char)('0' + (u32)(v % 10));
    } while (v /= 10);
    for (i = 0; i < n; ++i) {
        t[i] = r[n - 1 - i];
    }
    t[n] = 0;
}

static u32 setup(Ctl *c, const Req *q, const char **type) {
    Pl p;
    u32 o = pl_open(&p, q->body, q->n), s, x, i, at, n, k;
    i32 r, a, d;
    unsigned long long id;
    char salt[48];
    if (!o || pl_kind(&p, o) != 13) {
        return 400;
    }
    if (line_ok()) {
        rpt_s("  fields:");
        pl_names(&p, o);
        rpt_nl();
    }
    r = p_root();
    s = pl_get(&p, o, "streams");
    if (pl_kind(&p, s) == 10) {
        a = p_array(r, "streams");
        n = pl_items(&p, s, &at);
        for (i = 0; i < n && i < 8; ++i) {
            x = pl_item(&p, s, i);
            k = pl_num(&p, pl_get(&p, x, "type"));
            if (line_ok()) {
                rpt_s("  stream ");
                rpt_u(k);
                rpt_s(":");
                pl_names(&p, x);
                rpt_nl();
            }
            if (k == 100 || k == 101) {
                u8 key[32];
                u32 fmt = pl_num(&p, pl_get(&p, x, "audioFormat")), use = pl_get(&p, x, "audioType"), w = 0, m = 0,
                    was = line_count;
                if (pl_kind(&p, use) == 5) {
                    m = pl_len(&p, use, &w);
                }
                if (!pl_int(&p, pl_get(&p, x, "streamConnectionID"), &id)) {
                    id = 0;
                }
                add((u8 *)salt, 0, "DataStream-Salt");
                decimal(id, salt + 15);
                hkdf(c->shared, 32, salt, "DataStream-Output-Encryption-Key", key);
                line_count = 0;
                rpt_s("  sound ");
                rpt_u(k);
                rpt_c(' ');
                if (m) {
                    clean(p.b + w, m > 24 ? 24 : m);
                }
                rpt_s(", format ");
                rpt_x(fmt);
                rpt_s(", delay ");
                rpt_u(pl_num(&p, pl_get(&p, x, "audioLatencyMs")));
                rpt_s(" ms");
                line_count = was;
                if (!sound_open(k, fmt, k == 100 && m == 5 && !memcmp(p.b + w, "media", 5), id, key)) {
                    rpt_s(": declined");
                    rpt_nl();
                    continue;
                }
                // does it want the microphone? The same rule as in the BMW project
                if (k == 100) {
                    u32 in = pl_get(&p, x, "input"), port = pl_num(&p, pl_get(&p, x, "dataPort"));
                    int call = m == 9 && !memcmp(p.b + w, "telephony", 9);
                    if (call || (m == 17 && !memcmp(p.b + w, "speechRecognition", 17)) ||
                        (((m == 7 && !memcmp(p.b + w, "default", 7)) ||
                          (m == 13 && !memcmp(p.b + w, "compatibility", 13))) &&
                         (in ? p.b[in] == 9 || pl_num(&p, in) : port))) {
                        hkdf(c->shared, 32, salt, "DataStream-Input-Encryption-Key", key);
                        rpt_s(mic_want(sound_rate(fmt), sound_channels(fmt),
                                       pl_num(&p, pl_get(&p, x, "framesPerPacket")), port, call, key)
                                  ? ", with the microphone"
                                  : ", MICROPHONE NOT POSSIBLE");
                    }
                }
                rpt_nl();
                d = p_dict(a, NULL);
                p_int(d, "type", k);
                p_int(d, "dataPort", PORT_SOUND + k - 100);
                p_int(d, "controlPort", PORT_SOUND_CTL + k - 100);
                p_int(d, "streamConnectionID", id);
                continue;
            }
            if (k != 110) {
                continue; // everything else is left out of the answer, which declines it
            }
            if (!pl_int(&p, pl_get(&p, x, "streamConnectionID"), &id)) {
                rpt_s("  the stream has no number");
                rpt_nl();
                return 400;
            }
            add((u8 *)salt, 0, "DataStream-Salt");
            decimal(id, salt + 15);
            hkdf(c->shared, 32, salt, "DataStream-Output-Encryption-Key", video.key);
            video.nonce = 0;
            video.hn = 0;
            airplay.keyed = 1;
            d = p_dict(a, NULL);
            p_int(d, "type", 110);
            p_int(d, "dataPort", PORT_SCREEN);
        }
    } else {
        airplay.timing_port = pl_num(&p, pl_get(&p, o, "timingPort"));
        if (airplay.timing_port > 65535) {
            airplay.timing_port = 0;
        }
        memcpy(airplay.peer_mac, tcp[c->t].mac, 6);
        memcpy(airplay.peer_ip, tcp[c->t].ip, 16);
        airplay.setup = 1;
        if (!airplay.t_setup) {
            airplay.t_setup = GetTickCount();
        }
        p_int(r, "timingPort", PORT_TIMING);
        p_int(r, "eventPort", PORT_EVENT);
        a = p_array(r, "enabledFeatures");
        p_text(a, NULL, "viewAreas");
        x = pl_get(&p, o, "keepAliveLowPower");
        if (x && (p.b[x] == 9 || pl_num(&p, x) == 1)) {
            p_int(r, "keepAlivePort", PORT_TIMING + 1);
        }
    }
    *type = PLIST;
    return 200;
}

static void stop_sound(const Pl *p, u32 s) {
    u32 i, at, n = s && pl_kind(p, s) == 10 ? pl_items(p, s, &at) : 0;
    if (!s) {
        sound_close(100);
        sound_close(101);
    }
    for (i = 0; i < n && i < 8; ++i) {
        sound_close(pl_num(p, pl_get(p, pl_item(p, s, i), "type")));
    }
}

static void call_state(const Pl *p, u32 o);

static void command(const Pl *p, u32 o, const u8 *s, u32 n) {
    static u32 modes;
    // who has the screen (1) and the speakers (2): 1 the iPhone, 2 the car. Each new state once
    if (n == 12 && !memcmp(s, "modesChanged", 12)) {
        static u32 last, shown;
        u32 h = p->n, i;
        for (i = 0; i < p->n; ++i) {
            h = h * 31 + p->b[i];
        }
        if (h != last && shown < 24) {
            ++shown;
            rpt_s("  modes ");
            pl_show(p, pl_get(p, o, "params"), 6);
            rpt_nl();
        }
        last = h;
        call_state(p, o);
        return;
    }
    if (n == 9 && !memcmp(s, "requestUI", 9)) {
        live_car();
    }
    if (n == 9 && !memcmp(s, "duckAudio", 9)) {
        sound_duck(1);
    }
    if (n == 11 && !memcmp(s, "unduckAudio", 11)) {
        sound_duck(0);
    }
    if (n == 12 && !memcmp(s, "modesChanged", 12) && modes++ > 2) {
        return;
    }
    if (line_ok()) {
        rpt_s("  command ");
        clean(s, n > 40 ? 40 : n);
        rpt_nl();
    }
}

static int request(Ctl *c, const Req *q) {
    const char *type = NULL;
    u32 n = 0, status = 200, len, quiet = 0;
    const char *e = q->path + strlen(q->path);
    int ok, was = c->c.on;
#define ENDS(s) (strlen(q->path) >= sizeof s - 1 && !strcmp(e - (sizeof s - 1), s))
    ++airplay.requests;
    airplay.t_active = GetTickCount();
    if (!strcmp(q->method, "POST") && ENDS("/feedback")) {
        static u32 seen;
        quiet = seen++ > 0;
    }
    // its name goes to the report below
    if (q->n && !strcmp(q->method, "POST") && ENDS("/command")) {
        quiet = 1;
    }
    if (!quiet && line_ok()) {
        rpt_s(q->method);
        if (q->path[0] == '/') {
            rpt_c(' ');
            clean((const u8 *)q->path, strlen(q->path));
        }
        rpt_s(", ");
        rpt_u(q->n);
        rpt_s(" bytes");
        if (was) {
            rpt_s(", encrypted");
        }
        rpt_nl();
    }
    if (ENDS("/info")) {
        n = info(body_buffer, sizeof body_buffer);
        type = PLIST;
        if (!n) {
            status = 500;
        }
    } else if (ENDS("/auth-setup")) {
        n = auth_setup(q->body, q->n, body_buffer);
        type = "application/octet-stream";
        if (!n) {
            status = 400;
            type = NULL;
        }
    } else if (!was && ENDS("/pair-setup")) {
        n = pair_setup(q->body, q->n, body_buffer);
        type = "application/pairing+tlv8";
    } else if (!was && ENDS("/pair-verify")) {
        n = pair_verify(c, q->body, q->n, body_buffer);
        type = "application/pairing+tlv8";
    } else if (!was || ENDS("/pair-setup") || ENDS("/pair-verify")) {
        status = 403;
    } else if (!strcmp(q->method, "SETUP")) {
        status = setup(c, q, &type);
        if (status == 200 && !(n = p_write(body_buffer, sizeof body_buffer))) {
            status = 500;
            type = NULL;
        }
    } else if (!strcmp(q->method, "RECORD")) {
        airplay.record = 1;
    } else if (!strcmp(q->method, "TEARDOWN")) {
        Pl p;
        u32 o = pl_open(&p, q->body, q->n);
        if (!pl_get(&p, o, "streams")) {
            airplay.closed = 1;
        }
        stop_sound(&p, pl_get(&p, o, "streams"));
        if (line_ok()) {
            rpt_s("  fields:");
            if (o) {
                pl_names(&p, o);
            }
            rpt_nl();
        }
    } else if (ENDS("/command")) {
        Pl p;
        u32 o = pl_open(&p, q->body, q->n), t = o ? pl_get(&p, o, "type") : 0, at;
        if (pl_kind(&p, t) == 5) {
            u32 k = pl_len(&p, t, &at);
            command(&p, o, p.b + at, k);
        }
    } else if (ENDS("/feedback")) {
        if (sound_feedback()) {
            if ((n = p_write(body_buffer, sizeof body_buffer))) {
                type = PLIST;
            }
        }
    }
    if (status != 200) {
        rpt_s("  answered with ");
        rpt_u(status);
        rpt_nl();
        n = 0;
    }
    len = response(q, status, type, n);
    ok = was ? cipher_send(&c->c, c->t, wire_buffer, len) : tcp_write(c->t, wire_buffer, len);
    // the names are from the iPhone's side
    if (ok && !was && c->verified) {
        cipher_start(&c->c, control_raw[c - controls], c->shared, "Control-Salt", "Control-Write-Encryption-Key",
                     "Control-Read-Encryption-Key");
    }
    return ok;
}

// Takes one complete message from the front. 0 = not complete yet, -1 = nonsense, otherwise its size
static int next_request(u8 *b, u32 n, Req *q) {
    u32 h, i, k, len = 0;
    char *s = (char *)b, *l;
    for (h = 0; h + 4 <= n && memcmp(b + h, "\r\n\r\n", 4); ++h) {
    }
    if (h + 4 > n) {
        return n > 16384 ? -1 : 0;
    }
    memset(q, 0, sizeof *q);
    for (i = 0; i < h && b[i] != '\r'; ++i) {
    }
    k = i + 2;
    q->method = s;
    q->path = q->proto = "";
    for (l = s, i = 0; l < s + k - 2; ++l) {
        if (*l == ' ') {
            if (++i == 1) {
                q->path = l + 1;
            } else if (i == 2) {
                q->proto = l + 1;
                break;
            }
        }
    }
    if (i != 2 && memcmp(b, "RTSP/", 5) && memcmp(b, "HTTP/", 5)) {
        return -1;
    }
    while (k < h + 2) {
        u32 e = k, c;
        while (b[e] != '\r' || b[e + 1] != '\n') {
            ++e;
        }
        for (c = k; c < e && b[c] != ':'; ++c) {
        }
        if (c < e) {
            static const char *want[2] = {"content-length", "cseq"};
            u32 w, j, v = c + 1;
            while (v < e && b[v] == ' ') {
                ++v;
            }
            for (w = 0; w < 2; ++w) {
                for (j = 0; j < c - k && want[w][j] && (b[k + j] | 32) == want[w][j]; ++j) {
                }
                if (j != c - k || want[w][j]) {
                    continue;
                }
                if (w == 0) {
                    for (; v < e && b[v] >= '0' && b[v] <= '9' && len < 1000000; ++v) {
                        len = len * 10 + (u32)(b[v] - '0');
                    }
                } else {
                    for (j = 0; v < e && j < 15; ++v) {
                        q->cseq[j++] = (char)b[v];
                    }
                }
            }
        }
        k = e + 2;
    }
    if (len > 60000) {
        return -1;
    }
    if (n - h - 4 < len) {
        return 0;
    }
    // cuts the first line into its words
    for (l = s; *l != '\r'; ++l) {
        if (*l == ' ') {
            *l = 0;
        }
    }
    *l = 0;
    q->body = b + h + 4;
    q->n = len;
    return (int)(h + 4 + len);
}

// ---- the event channel: here we ask and the iPhone answers ----------------------------------------------------------
// sends the list that was just made
static int event_send(void) {
    char d[12];
    u32 n = p_write(body_buffer, sizeof body_buffer), k;
    if (!event_channel.c.on || !n) {
        return 0;
    }
    k = add(wire_buffer, 0, "POST /command RTSP/1.0\r\nContent-Type: " PLIST "\r\nContent-Length: ");
    digits(d, n);
    k = add(wire_buffer, k, d);
    k = add(wire_buffer, k, "\r\nCSeq: ");
    digits(d, ++event_channel.cseq);
    k = add(wire_buffer, k, d);
    k = add(wire_buffer, k, "\r\n\r\n");
    memcpy(wire_buffer + k, body_buffer, n);
    ++event_channel.sent;
    return cipher_send(&event_channel.c, event_channel.t, wire_buffer, k + n);
}

static int hid_send(const char *id, const u8 *r, u32 n) {
    i32 d = p_root();
    p_text(d, "type", "hidSendReport");
    p_text(d, "uuid", id);
    p_data(d, "hidReport", r, n);
    return event_send();
}

static int touch(int down, u32 x, u32 y) {
    static u8 r[12];
    memset(r, 0, 12);
    r[1] = (u8)down;
    putle16(r + 2, x);
    putle16(r + 4, y);
    r[6] = 1;
    return hid_send(TOUCH_ID, r, 12);
}

// pressed and released
static int button(const char *id, u32 which) {
    static u8 r[2];
    r[0] = (u8)which;
    r[1] = 0;
    return hid_send(id, r, 1) && hid_send(id, r + 1, 1);
}

// CarPlay shows this app. The address of the phone app is from memory of Apple's own accessory code, without a public
// source. It opens the app in the car. The report says when the iPhone refuses it.
static int open_app(const char *url) {
    i32 d = p_root();
    p_text(d, "type", "requestUI");
    d = p_dict(d, "params");
    p_text(d, "url", url);
    return event_send();
}

// The phone button during a call. If a press changed nothing, the next one sends the other signal.
// The report shows which one the iPhone obeyed.
static int phone_button(void) {
    static const u8 SIGNALS[2][2] = {{PHONE_HOOK, PHONE_FLASH}, {PHONE_DROP, PHONE_HOOK}};
    u32 which = SIGNALS[call_on][phone_press++ % 2];
    rpt_s(call_on ? "  phone button: hang up, signal " : "  phone button: answer, signal ");
    rpt_u(which);
    rpt_nl();
    return button(PHONE_ID, which);
}

// The voice button: Siri, as if it was held for a moment
static int siri(void) {
    u32 i;
    for (i = 2; i <= 3; ++i) {
        i32 d = p_root();
        p_text(d, "type", "requestSiri");
        d = p_dict(d, "params");
        p_int(d, "siriAction", i);
        if (!event_send()) {
            return 0;
        }
    }
    return 1;
}

// A call counts as answered when the iPhone has one (2) and somebody speaks (1, speechMode 1). While it only rings the
// button answers. Who has it: entity 1 = the iPhone, 0 = nobody.
static void call_state(const Pl *p, u32 o) {
    u32 l = pl_get(p, pl_get(p, o, "params"), "appStates"), at, i,
        n = l && pl_kind(p, l) == 10 ? pl_items(p, l, &at) : 0, call = 0, speech = 0, was = call_on;
    if (!n) {
        return;
    }
    for (i = 0; i < n && i < 16; ++i) {
        u32 x = pl_item(p, l, i), id = pl_num(p, pl_get(p, x, "appStateID"));
        if (pl_num(p, pl_get(p, x, "entity")) != 1) {
            continue;
        }
        if (id == 2) {
            call = 1;
        }
        if (id == 1 && pl_num(p, pl_get(p, x, "speechMode")) == 1) {
            speech = 1;
        }
    }
    if (call && !call_there) {
        live_show(1); // somebody calls: the screen shows who
    }
    if (call != call_there || (call && speech) != was) {
        phone_press = 0;
        rpt_s(!call ? "  the call is over" : speech ? "  a call is on" : "  a call rings");
        rpt_nl();
    }
    call_there = call;
    call_on = call && speech;
}

// ---- the picture: 128 bytes of header, then the content. Type 0 = picture (encrypted), 1 = settings of the decoder --
static int screen_data(const u8 *p, u32 n) {
    u32 k;
    u8 nonce[12];
    LARGE a, b, f;
    while (n) {
        if (video.hn < 128) {
            k = 128 - video.hn;
            if (k > n) {
                k = n;
            }
            memcpy(video.hdr + video.hn, p, k);
            video.hn += k;
            p += k;
            n -= k;
            if (video.hn < 128) {
                return 1;
            }
            video.len = le(video.hdr, 4);
            video.got = 0;
            if (video.len > 8u << 20) {
                rpt_s("video: impossible size ");
                rpt_u(video.len);
                rpt_nl();
                return 0;
            }
            if (!(video.to = take_room(video.len))) {
                ++video.no_room;
                if (video.ended) {
                    return 0;
                }
            }
        }
        k = video.len - video.got;
        if (k > n) {
            k = n;
        }
        if (k) {
            if (video.to) {
                memcpy(video.to + video.got, p, k);
            }
            video.got += k;
            p += k;
            n -= k;
        }
        if (video.got < video.len) {
            return 1;
        }
        video.hn = 0;
        k = video.len;
        video.bytes += 128 + video.len;
        if (video.hdr[4] == 0) {
            if (k < 16) {
                continue;
            }
            if (!video.to) {
                ++video.nonce;
                continue;
            }
            count_nonce(video.nonce, nonce);
            QueryPerformanceCounter(&a);
            if (!unseal(video.key, nonce, video.hdr, 128, video.to, k, video.to)) {
                rpt_s("video: picture ");
                rpt_u(video.frames);
                rpt_s(" cannot be decrypted, ");
                rpt_u(k);
                rpt_s(" bytes");
                rpt_nl();
                return 0;
            }
            QueryPerformanceCounter(&b);
            QueryPerformanceFrequency(&f);
            if (f.lo > 1000) {
                video.decrypt_us += (b.lo - a.lo) * 100u / (f.lo / 10000u + !(f.lo / 10000u));
            }
            ++video.nonce;
            k -= 16;
            video.last = GetTickCount();
            if (!video.frames++) {
                video.first = video.last;
                rpt_s("FIRST PICTURE, ");
                rpt_u(k);
                rpt_s(" bytes");
                rpt_nl();
            }
            if (k > video.big) {
                video.big = k;
            }
        } else if (!video.to) {
            continue;
        } else if (video.hdr[4] == 1) {
            ++video.configs;
            if (video.configs <= 3) {
                rpt_s("video settings: ");
                rpt_u(k);
                rpt_s(" bytes ");
                rpt_b(video.to, k > 60 ? 60 : k);
                rpt_nl();
            }
        } else {
            ++video.other;
            continue;
        }
        take_done(video.to, k);
    }
    return 1;
}

// ---- called by the network ------------------------------------------------------------------------------------------
// a header or a content that is not complete
static int air_waits(int t) {
    return tcp[t].app == K_SCREEN && t == video.t && !video.ended && video.hn > 0;
}

static int air_port(u32 port) {
    return port == PORT_CTL                       ? K_CTL
           : port == PORT_EVENT && airplay.setup  ? K_EVENT
           : port == PORT_SCREEN && airplay.keyed ? K_SCREEN
                                                  : K_NONE;
}

static Ctl *ctl_of(int t) {
    u32 i;
    for (i = 0; i < CTLS; ++i) {
        if (controls[i].in && controls[i].t == t) {
            return &controls[i];
        }
    }
    return NULL;
}

static void air_open(int t) {
    u32 i;
    if (tcp[t].app == K_CTL) {
        for (i = 0; i < CTLS && controls[i].in; ++i) {
        }
        if (i == CTLS) {
            rpt_s("too many control connections");
            rpt_nl();
            tcp_reset(t);
            return;
        }
        memset(&controls[i], 0, sizeof controls[i]);
        controls[i].t = t;
        controls[i].in = control_input[i];
        airplay.t_active = GetTickCount();
        if (!airplay.t_connect) {
            airplay.t_connect = GetTickCount();
            rpt_s("THE IPHONE CONNECTS");
            rpt_nl();
        }
    } else if (tcp[t].app == K_EVENT) {
        if (event_channel.c.on || !airplay.have_shared) {
            tcp_reset(t);
            return;
        }
        memset(&event_channel, 0, sizeof event_channel);
        event_channel.t = t;
        cipher_start(&event_channel.c, control_raw[CTLS], airplay.shared, "Events-Salt", "Events-Read-Encryption-Key",
                     "Events-Write-Encryption-Key");
        rpt_s("event channel is open");
        rpt_nl();
    } else {
        video.t = t;
        video.hn = 0;
        video.ended = 0;
        rpt_s("video channel is open");
        rpt_nl();
    }
}

static int air_data(int t, const u8 *p, u32 n) {
    Ctl *c;
    Req q;
    int k;
    u32 at = 0, len;
    Cipher *s;
    u8 *in;
    u32 *have;
    if (tcp[t].app == K_SCREEN) {
        return screen_data(p, n);
    }
    if (tcp[t].app == K_EVENT) {
        s = &event_channel.c;
        in = control_input[CTLS];
        have = &event_channel.n;
        c = NULL;
    } else {
        c = ctl_of(t);
        if (!c) {
            return 0;
        }
        s = &c->c;
        in = c->in;
        have = &c->n;
    }
    if (s->on) {
        if (!cipher_take(s, p, n, in, have, 65999)) {
            rpt_s(c ? "control channel: cannot decrypt" : "event channel: cannot decrypt");
            rpt_nl();
            return 0;
        }
    } else {
        if (n > 65999 - *have) {
            return 0;
        }
        memcpy(in + *have, p, n);
        *have += n;
    }
    while ((k = next_request(in + at, *have - at, &q)) > 0) {
        at += (u32)k;
        if (c) {
            int was = s->on;
            if (!request(c, &q)) {
                rpt_s("an answer could not be sent");
                rpt_nl();
                return 0;
            }
            if (!was && s->on && at < *have) {
                u32 rest = *have - at;
                memcpy(wire_buffer, in + at, rest < sizeof wire_buffer ? rest : 0);
                *have = at;
                if (rest >= sizeof wire_buffer || !cipher_take(s, wire_buffer, rest, in, have, 65999)) {
                    return 0;
                }
            }
        } else if (!memcmp(q.method, "RTSP/", 5) || !memcmp(q.method, "HTTP/", 5)) {
            ++event_channel.answers;
            if (memcmp(q.path, "200", 3)) {
                ++event_channel.refused;
                if (line_ok()) {
                    rpt_s("the iPhone refused a request: ");
                    for (len = 0; len < 3 && q.path[len] >= ' '; ++len) {
                        rpt_c(q.path[len]);
                    }
                    rpt_nl();
                }
            }
        } else {
            len = response(&q, 200, NULL, 0);
            if (!cipher_send(&event_channel.c, event_channel.t, wire_buffer, len)) {
                return 0;
            }
        }
    }
    if (k < 0) {
        rpt_s("unreadable request");
        rpt_nl();
        return 0;
    }
    memmove(in, in + at, *have - at);
    *have -= at;
    return 1;
}

static void air_closed(int t) {
    Ctl *c = ctl_of(t);
    u32 i, left = 0;
    if (tcp[t].app == K_CTL) {
        if (c) {
            c->in = NULL;
            for (i = 0; i < CTLS; ++i) {
                left += controls[i].in != NULL;
            }
            if (c->verified && !left) {
                airplay.closed = 1;
            }
        }
        if (line_ok()) {
            rpt_s("control connection ended");
            rpt_nl();
        }
    } else if (tcp[t].app == K_EVENT) {
        event_channel.c.on = 0;
        rpt_s("event channel ended");
        rpt_nl();
    } else if (t == video.t) {
        video.ended = 1;
        video.t_end = GetTickCount();
        rpt_s("video channel ended");
        rpt_nl();
    }
}

// The clocks: every side may ask the other for its time.
static void ntp_now(u8 *p) {
    u32 t = GetTickCount();
    put32(p, t / 1000 + 86400);
    put32(p + 4, t % 1000 * 4294967u);
}

static unsigned long long ntp_at(const u8 *p) {
    return (unsigned long long)be32(p) << 32 | be32(p + 4);
}

// the time on the iPhone's clock
static void clock_now(unsigned long long *t) {
    u8 b[8];
    ntp_now(b);
    *t = ntp_at(b) + clock_off;
}

// the answers that came back fastest tell it best
static void clock_answer(const u8 *p) {
    u8 b[8];
    unsigned long long t1 = ntp_at(p + 8), t2 = ntp_at(p + 16), t3 = ntp_at(p + 24), t4;
    u32 trip;
    ntp_now(b);
    t4 = ntp_at(b);
    if ((t4 - t1) >> 32) {
        return;
    }
    // in 1 / 65536 seconds
    trip = (u32)((t4 - t1) >> 16);
    if (clock_best && trip > clock_best + 200) {
        clock_best += 20;
        return;
    }
    clock_best = trip ? trip : 1;
    clock_off = t2 - t1 + (unsigned long long)((long long)((t3 - t4) - (t2 - t1)) >> 1);
}

static void air_udp(u32 port, const u8 *p, u32 n, const u8 *mac, const u8 *ip, u32 from) {
    u8 r[32];
    if (sound_udp(port, p, n)) {
        return;
    }
    if (port != PORT_TIMING || n < 32) {
        return;
    }
    if (p[1] == 211) {
        ++airplay.timing_got;
        clock_answer(p);
        return;
    }
    if (p[1] != 210) {
        return;
    }
    memset(r, 0, 32);
    r[0] = 0x80;
    r[1] = 211;
    r[3] = 7;
    memcpy(r + 8, p + 24, 8);
    ntp_now(r + 16);
    ntp_now(r + 24);
    udp_send(mac, ip, PORT_TIMING, from, r, 32);
}

static void air_tick(void) {
    u8 r[32];
    u32 now = GetTickCount();
    if (!airplay.timing_port || airplay.closed || (airplay.timing_sent && now - airplay.last_timing < 1000)) {
        return;
    }
    airplay.last_timing = now;
    ++airplay.timing_sent;
    memset(r, 0, 32);
    r[0] = 0x80;
    r[1] = 210;
    r[3] = 7;
    ntp_now(r + 24);
    udp_send(airplay.peer_mac, airplay.peer_ip, PORT_TIMING, airplay.timing_port, r, 32);
}

// Before every session
static void air_fresh(void) {
    memset(&airplay, 0, sizeof airplay);
    memset(&video, 0, sizeof video);
    memset(&event_channel, 0, sizeof event_channel);
    memset(controls, 0, sizeof controls);
    clock_off = 0;
    clock_best = 0;
    line_count = 0;
    call_on = call_there = phone_press = 0;
}

static int air_start(const u8 *seed) {
    static const char HEX_DIGITS[] = "0123456789abcdef";
    u8 h[64];
    u32 i, k = 0;
    air_fresh();
    mbedtls_chachapoly_init(&cipher_context);
    if (seed) {
        memcpy(own_identity.seed, seed, 32);
    } else {
        own_identity.phones = 0;
        own_identity.fresh = 1;
        if (!rnd(own_identity.seed, 32)) {
            return 0;
        }
    }
    ed_public(own_identity.pub, own_identity.seed);
    h512(h, (const u8 *)"cpsess id", 9, own_identity.seed, 32, NULL, 0);
    h[6] = (u8)((h[6] & 15) | 0x40);
    h[8] = (u8)((h[8] & 0x3F) | 0x80);
    for (i = 0; i < 16; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) {
            own_identity.id[k++] = '-';
        }
        own_identity.id[k++] = HEX_DIGITS[h[i] >> 4];
        own_identity.id[k++] = HEX_DIGITS[h[i] & 15];
    }
    own_identity.id[k] = 0;
    if (!video_memory) {
        video_memory = VirtualAlloc(NULL, VIDEO_MAX + 8192, MEM_COMMIT, PAGE_READWRITE);
    }
    return video_memory != NULL;
}
