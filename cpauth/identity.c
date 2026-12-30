// Makes identity.bin, our own side of the pairing with an iPhone: a random seed, two random names, two RSA keys and
// their certificates. Everybody gets their own, because whoever has the keys counts as a trusted computer for the
// iPhone.
//
// Part of cplive.c, used by the installer. The random numbers of the system alone are not trusted: the exact moments of
// the touches, of the reading from the stick and of a few hundred short sleeps go in as well, see stir().
//
// Copyright (c) 2026 ewblom. Licence: GPL-3.0, see the file LICENSE. Sources of others: THIRD_PARTY_NOTICES.md.

static u8 stirred[64];

static void stir(u32 a, u32 b) {
    mbedtls_sha512_context h;

    struct {
        u32 a, b, tick;
        LARGE pc;
    } now;

    memset(&now, 0, sizeof now);
    now.a = a;
    now.b = b;
    now.tick = GetTickCount();
    QueryPerformanceCounter(&now.pc);
    mbedtls_sha512_init(&h);
    mbedtls_sha512_starts(&h, 0);
    mbedtls_sha512_update(&h, stirred, sizeof stirred);
    mbedtls_sha512_update(&h, (const u8 *)&now, sizeof now);
    mbedtls_sha512_finish(&h, stirred);
    mbedtls_sha512_free(&h);
}

static void identity_part(u32 *at, const void *p, u32 n) {
    memcpy(idfile + *at, &n, 4);
    memcpy(idfile + *at + 4, p, n);
    *at += 4 + n;
}

// Random, in the form of a UUID
static int identity_name(u32 *at) {
    static const char HEX[] = "0123456789ABCDEF";
    u8 r[16];
    char t[36];
    u32 i, k = 0;
    int e = mbedtls_ctr_drbg_random(&rng, r, sizeof r);
    r[6] = (r[6] & 15) | 0x40;
    r[8] = (r[8] & 0x3F) | 0x80;
    for (i = 0; i < 16; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) {
            t[k++] = '-';
        }
        t[k++] = HEX[r[i] >> 4];
        t[k++] = HEX[r[i] & 15];
    }
    identity_part(at, t, sizeof t);
    return e;
}

// Signed by rootkey, without names, as the iPhone's own software makes them
static int identity_certificate(u32 *at, mbedtls_pk_context *key, int authority) {
    static mbedtls_x509write_cert w;
    static u8 der[2048];
    u8 one = 1;
    int e;
    mbedtls_x509write_crt_init(&w);
    mbedtls_x509write_crt_set_version(&w, MBEDTLS_X509_CRT_VERSION_3);
    mbedtls_x509write_crt_set_md_alg(&w, MBEDTLS_MD_SHA256);
    mbedtls_x509write_crt_set_subject_key(&w, key);
    mbedtls_x509write_crt_set_issuer_key(&w, &rootkey);
    e = mbedtls_x509write_crt_set_serial_raw(&w, &one, 1);
    if (!e) {
        e = mbedtls_x509write_crt_set_validity(&w, "20200101000000", "20400101000000");
    }
    if (!e) {
        e = mbedtls_x509write_crt_set_basic_constraints(&w, authority, -1);
    }
    if (!e && !authority) {
        e = mbedtls_x509write_crt_set_key_usage(&w,
                                                MBEDTLS_X509_KU_DIGITAL_SIGNATURE | MBEDTLS_X509_KU_KEY_ENCIPHERMENT);
    }
    if (!e) {
        e = mbedtls_x509write_crt_der(&w, der, sizeof der, mbedtls_ctr_drbg_random, &rng);
    }
    mbedtls_x509write_crt_free(&w);
    if (e <= 0) {
        return e ? e : -1;
    }
    identity_part(at, der + sizeof der - e, (u32)e);
    return 0;
}

// Leaves it in idfile and returns its size, 0 = failed. Takes about a minute.
static u32 identity_make(void) {
    static u8 der[2048];
    mbedtls_pk_context *const keys[] = {&rootkey, &hostkey};
    u8 seed[32], again[32];
    u32 at = 8, i;
    int e, n;
    // never keys that somebody could guess
    if (!CeGenRandom(sizeof seed, seed) || !CeGenRandom(sizeof again, again) || !memcmp(seed, again, sizeof seed)) {
        return 0;
    }
    for (i = 0; i < 512; ++i) {
        stir(i, stirred[i & 63]);
        Sleep(i & 1);
    }
    id_seed.p = stirred;
    id_seed.n = sizeof stirred;
    mbedtls_ctr_drbg_init(&rng);
    e = mbedtls_ctr_drbg_seed(&rng, entropy, NULL, NULL, 0);
    for (i = 0; i < 2; ++i) {
        mbedtls_pk_init(keys[i]);
        if (!e) {
            e = mbedtls_pk_setup(keys[i], mbedtls_pk_info_from_type(MBEDTLS_PK_RSA));
        }
        if (!e) {
            e = mbedtls_rsa_gen_key(mbedtls_pk_rsa(*keys[i]), mbedtls_ctr_drbg_random, &rng, 2048, 65537);
        }
    }
    memcpy(idfile, "CPID1\0\0\0", 8);
    if (!e) {
        e = mbedtls_ctr_drbg_random(&rng, seed, sizeof seed);
        identity_part(&at, seed, sizeof seed);
    }
    for (i = 0; !e && i < 2; ++i) {
        e = identity_name(&at);
    }
    for (i = 0; !e && i < 2; ++i) {
        n = mbedtls_pk_write_key_der(keys[i], der, sizeof der);
        if (n <= 0) {
            e = n ? n : -1;
        } else {
            identity_part(&at, der + sizeof der - n, (u32)n);
        }
    }
    for (i = 0; !e && i < 2; ++i) {
        e = identity_certificate(&at, keys[i], !i);
    }
    return e || !identity(at) ? 0 : at;
}
