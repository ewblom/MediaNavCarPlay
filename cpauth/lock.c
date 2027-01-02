// Pairing and encryption: the iPhone's lockdown service (port 62078, XML property lists), and TLS on it.
//
// Part of cplive.c. identity.bin (made by identity.c) is our side of a pairing: two keys, two
// certificates, two random names. pairing.bin holds the public key of the iPhone that trusted us. It is needed to
// recognise the iPhone, and is stored next to the program.
//
// Copyright (c) 2026 ewblom. Licence: GPL-3.0, see the file LICENSE. Sources of others: THIRD_PARTY_NOTICES.md.

typedef struct {
    Conn *c;
    mbedtls_ssl_context ssl;
    u8 tls;
} Stream;

static struct {
    const u8 *p;
    u32 n;
} id_seed, id_host, id_buid, id_rootkey, id_hostkey, id_rootcrt, id_hostcrt;

static u8 idfile[8192], phone_key[600];
static u32 phone_key_length;
static int new_pairing;
static mbedtls_ctr_drbg_context rng;
static mbedtls_ssl_config tls_conf;
static mbedtls_x509_crt hostcrt;
static mbedtls_pk_context hostkey, rootkey;
static char request_text[24576], answer_text[65536];
static u32 request_length;
static int request_bad;
#define LABEL "headunit-carplay"

static void err(const char *what, int e) {
    rpt_s(what);
    rpt_s(": -");
    rpt_x((u32)-e);
    rpt_nl();
}

static int entropy(void *x, unsigned char *out, size_t n) {
    static u32 count;

    static struct {
        u8 sys[32];
        u32 count, tick;
        LARGE pc;
    } mix;

    mbedtls_sha512_context h;
    u8 d[64];
    u32 k;
    while (n) {
        mix.count = ++count;
        mix.tick = GetTickCount();
        QueryPerformanceCounter(&mix.pc);
        if (!CeGenRandom(sizeof mix.sys, mix.sys) && count == 1) {
            rpt_s("note: no random numbers from the system, only from identity.bin and the clock");
            rpt_nl();
        }
        mbedtls_sha512_init(&h);
        mbedtls_sha512_starts(&h, 0);
        mbedtls_sha512_update(&h, id_seed.p, id_seed.n);
        mbedtls_sha512_update(&h, (const u8 *)&mix, sizeof mix);
        mbedtls_sha512_finish(&h, d);
        mbedtls_sha512_free(&h);
        k = n > 64 ? 64 : n;
        memcpy(out, d, k);
        out += k;
        n -= k;
    }
    return 0;
}

static int identity(u32 n) {
    u32 at = 8, i, len;

    struct {
        const u8 **p;
        u32 *n;
    } f[7] = {{&id_seed.p, &id_seed.n},       {&id_host.p, &id_host.n},       {&id_buid.p, &id_buid.n},
              {&id_rootkey.p, &id_rootkey.n}, {&id_hostkey.p, &id_hostkey.n}, {&id_rootcrt.p, &id_rootcrt.n},
              {&id_hostcrt.p, &id_hostcrt.n}};

    if (n < 8 || memcmp(idfile, "CPID1\0\0\0", 8)) {
        return 0;
    }
    for (i = 0; i < 7; ++i) {
        if (n - at < 4) {
            return 0;
        }
        memcpy(&len, idfile + at, 4);
        at += 4;
        if (!len || len > n - at) {
            return 0;
        }
        *f[i].p = idfile + at;
        *f[i].n = len;
        at += len;
    }
    return id_seed.n == 32 && id_host.n == 36 && id_buid.n == 36;
}

static int crypto_start(void) {
    int e;
    mbedtls_ctr_drbg_init(&rng);
    mbedtls_ssl_config_init(&tls_conf);
    mbedtls_x509_crt_init(&hostcrt);
    mbedtls_pk_init(&hostkey);
    mbedtls_pk_init(&rootkey);
    if ((e = mbedtls_ctr_drbg_seed(&rng, entropy, NULL, NULL, 0))) {
        err("random numbers", e);
        return 0;
    }
    if ((e = mbedtls_pk_parse_key(&hostkey, id_hostkey.p, id_hostkey.n, NULL, 0, mbedtls_ctr_drbg_random, &rng)) ||
        (e = mbedtls_pk_parse_key(&rootkey, id_rootkey.p, id_rootkey.n, NULL, 0, mbedtls_ctr_drbg_random, &rng)) ||
        (e = mbedtls_x509_crt_parse_der(&hostcrt, id_hostcrt.p, id_hostcrt.n))) {
        err("identity.bin", e);
        return 0;
    }
    if ((e = mbedtls_ssl_config_defaults(&tls_conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                         MBEDTLS_SSL_PRESET_DEFAULT)) ||
        (e = mbedtls_ssl_conf_own_cert(&tls_conf, &hostcrt, &hostkey))) {
        err("TLS setup", e);
        return 0;
    }
    // no authority to ask: tls_start() compares the iPhone's key itself
    mbedtls_ssl_conf_authmode(&tls_conf, MBEDTLS_SSL_VERIFY_NONE);
    mbedtls_ssl_conf_rng(&tls_conf, mbedtls_ctr_drbg_random, &rng);
    return 1;
}

// what one stream_write makes, to send it in one piece
static struct {
    u32 on, n;
    u8 b[sizeof request_text + 512];
} held;

static int whole_words; // 1: encrypted transfers get a length without a weak byte, see mux.c
static u32 repaired;

static int bio_send(void *s, const unsigned char *b, size_t n) {
    if (held.on) {
        if (n > sizeof held.b - held.n) {
            return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
        }
        memcpy(held.b + held.n, b, n);
        held.n += n;
        return (int)n;
    }
    return conn_write(((Stream *)s)->c, b, n) ? (int)n : MBEDTLS_ERR_SSL_INTERNAL_ERROR;
}

// One wrong byte makes an encrypted message worthless. The place of the weak byte is known, and only its right value
// passes the check of the message. end: what has come so far of the message that starts at in_hdr
static void message_repair(Stream *s, const u8 *end) {
    static u8 trial[MBEDTLS_SSL_IN_CONTENT_LEN + 256];
    mbedtls_ssl_context *ssl = &s->ssl;
    u8 *h = ssl->MBEDTLS_PRIVATE(in_hdr);
    u32 all = (u32)(end - h), n = all - 5, i, v, at;
    mbedtls_record m;
    if (!ssl->MBEDTLS_PRIVATE(transform_in) || all < 5 || be16(h + 3) != n || n > sizeof trial) {
        return;
    }
    for (i = 0; i < WEAK && i < s->c->weak_n; ++i) {
        at = s->c->weak[i] - (s->c->taken - all) - 5;
        for (v = 0; at < n && v < 256; ++v) {
            memset(&m, 0, sizeof m);
            memcpy(m.ctr, ssl->MBEDTLS_PRIVATE(in_ctr), sizeof m.ctr);
            m.type = h[0];
            m.ver[0] = h[1];
            m.ver[1] = h[2];
            m.buf = trial;
            m.buf_len = m.data_len = n;
            memcpy(trial, h + 5, n);
            trial[at] ^= (u8)v;
            if (!mbedtls_ssl_decrypt_buf(ssl, ssl->MBEDTLS_PRIVATE(transform_in), &m)) {
                h[5 + at] ^= (u8)v;
                repaired += v != 0;
                return;
            }
        }
    }
}

static u32 bio_wait = 100; // cplive.c sets 0 while the network runs beside it

static int bio_recv(void *s, unsigned char *b, size_t n) {
    int r = conn_read(((Stream *)s)->c, b, n, bio_wait);
    if (r > 0) {
        message_repair(s, b + r);
    }
    return r > 0 ? r : r == 0 ? MBEDTLS_ERR_SSL_WANT_READ : MBEDTLS_ERR_SSL_CONN_EOF;
}

// This error stands for a damaged message, but also for one that is too short to be encrypted. Kind and length tell
// which.
static void bad_message(const Stream *s, int e) {
    const u8 *h = s->ssl.MBEDTLS_PRIVATE(in_hdr);
    u32 n = be16(h + 3);
    if (e != MBEDTLS_ERR_SSL_INVALID_MAC) {
        return;
    }
    rpt_s("the message: kind ");
    rpt_u(h[0]);
    rpt_s(", length ");
    rpt_u(n);
    if (n == 2) {
        rpt_s(", not encrypted, TLS alert ");
        rpt_u(h[6]);
    }
    rpt_nl();
}

#define ANSWER_MS 10000u // in the car an answer takes less than a second
#ifndef TRUST_LATE
#define TRUST_LATE(t0) (GetTickCount() - (t0) > TRUST_MS)
#endif

static int tls_start(Stream *s) {
    int e;
    u32 t0 = GetTickCount();
    u8 der[600];
    const mbedtls_x509_crt *peer;
    mbedtls_ssl_init(&s->ssl);
    s->tls = 1;
    if ((e = mbedtls_ssl_setup(&s->ssl, &tls_conf)) || (e = mbedtls_ssl_set_hostname(&s->ssl, NULL))) {
        err("TLS setup", e);
        return 0;
    }
    mbedtls_ssl_set_bio(&s->ssl, s, bio_send, bio_recv, NULL);
    while ((e = mbedtls_ssl_handshake(&s->ssl))) {
        if (e != MBEDTLS_ERR_SSL_WANT_READ && e != MBEDTLS_ERR_SSL_WANT_WRITE) {
            if (e == MBEDTLS_ERR_SSL_FATAL_ALERT_MESSAGE) {
                rpt_s("the iPhone sent TLS alert ");
                rpt_u(s->ssl.MBEDTLS_PRIVATE(in_msg)[1]);
                rpt_s(" at step ");
                rpt_u((u32)s->ssl.MBEDTLS_PRIVATE(state));
                rpt_nl();
            }
            err("TLS failed", e);
            bad_message(s, e);
            return 0;
        }
        if (GetTickCount() - t0 > ANSWER_MS) {
            rpt_s("TLS failed: no answer");
            rpt_nl();
            return 0;
        }
    }
    // written to the end of der
    peer = mbedtls_ssl_get_peer_cert(&s->ssl);
    e = peer ? mbedtls_pk_write_pubkey_der((mbedtls_pk_context *)&peer->pk, der, sizeof der) : 0;
    if (e <= 0 || (u32)e != phone_key_length || memcmp(der + sizeof der - e, phone_key, phone_key_length)) {
        rpt_s("TLS refused: this is not the iPhone we paired with");
        rpt_nl();
        phone_key_length = 0; // another iPhone that knows us: the next try pairs with it, and its owner is asked
        return 0;
    }
    rpt_s("encrypted: ");
    rpt_s(mbedtls_ssl_get_version(&s->ssl));
    rpt_s(", ");
    rpt_s(mbedtls_ssl_get_ciphersuite(&s->ssl));
    rpt_s(", ");
    rpt_u(GetTickCount() - t0);
    rpt_s(" ms");
    rpt_nl();
    return 1;
}

static int stream_write(Stream *s, const u8 *p, u32 n) {
    int r;
    if (!s->tls) {
        return conn_write(s->c, p, n);
    }
    held.on = whole_words && n <= sizeof request_text;
    held.n = 0;
    while (n) {
        r = mbedtls_ssl_write(&s->ssl, p, n);
        if (r <= 0) {
            held.on = 0;
            err("TLS write", r);
            return 0;
        }
        p += r;
        n -= (u32)r;
    }
    if (!held.on) {
        return 1;
    }
    // an empty message is 29 bytes long, so each one moves the end by one byte
    for (r = 0; r < 3 && held.n & 3; ++r) {
        mbedtls_ssl_write(&s->ssl, p, 0);
    }
    held.on = 0;
    return conn_write(s->c, held.b, held.n);
}

static int stream_read(Stream *s, u8 *p, u32 n, u32 wait) {
    u32 t0 = GetTickCount();
    int r;
    if (!s->tls) {
        return conn_read(s->c, p, n, wait);
    }
    for (;;) {
        r = mbedtls_ssl_read(&s->ssl, p, n);
        if (r > 0) {
            return r;
        }
        if (r != MBEDTLS_ERR_SSL_WANT_READ && r != MBEDTLS_ERR_SSL_WANT_WRITE) {
            if (r && r != MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY && r != MBEDTLS_ERR_SSL_CONN_EOF) {
                err("TLS read", r);
                bad_message(s, r);
            }
            return -1;
        }
        if (GetTickCount() - t0 >= wait) {
            return 0;
        }
    }
}

static void stream_close(Stream *s) {
    if (s->tls) {
        mbedtls_ssl_free(&s->ssl);
        s->tls = 0;
    }
    conn_close(s->c);
    s->c = NULL;
}

// ---- property lists: we write the few requests we need, and look for single values in the flat answers --------------
static void a_n(const char *s, u32 n) {
    if (n > sizeof request_text - request_length) {
        request_bad = 1;
        return;
    }
    memcpy(request_text + request_length, s, n);
    request_length += n;
}

static void a_s(const char *s) {
    a_n(s, strlen(s));
}

static void a_str(const char *key, const char *v, u32 n) {
    a_s("<key>");
    a_s(key);
    a_s("</key><string>");
    a_n(v, n);
    a_s("</string>");
}

// PEM text, and that again as base64
static void a_cert(const char *key, const u8 *der, u32 n) {
    static u8 pem[3000];
    size_t k = 0, m = 0;
    int e = mbedtls_pem_write_buffer("-----BEGIN CERTIFICATE-----\n", "-----END CERTIFICATE-----\n", der, n, pem,
                                     sizeof pem, &k);
    a_s("<key>");
    a_s(key);
    a_s("</key><data>");
    // k counts the final 0
    if (e || k < 2 ||
        mbedtls_base64_encode((u8 *)request_text + request_length, sizeof request_text - request_length, &m, pem,
                              k - 1)) {
        request_bad = 1;
    } else {
        request_length += m;
    }
    a_s("</data>");
}

static void ask(const char *what) {
    request_length = 4;
    request_bad = 0;
    a_s("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n<plist version=\"1.0\"><dict>");
    a_str("Label", LABEL, sizeof LABEL - 1);
    a_str("Request", what, strlen(what));
}

static int answer(Stream *s) {
    u32 n = 0, all = 4, t0 = GetTickCount();
    int r;
    u8 *p = (u8 *)answer_text;
    a_s("</dict></plist>\n");
    while (!request_bad && request_length & 3) {
        a_s("\n"); // whole words, see mux.c
    }
    if (request_bad) {
        rpt_s("own request too large");
        rpt_nl();
        return 0;
    }
    put32((u8 *)request_text, request_length - 4);
    if (!stream_write(s, (const u8 *)request_text, request_length)) {
        return 0;
    }
    while (n < all) {
        if (GetTickCount() - t0 > ANSWER_MS) {
            rpt_s("no answer from the iPhone");
            rpt_nl();
            return 0;
        }
        r = stream_read(s, p + n, all - n, 1000);
        if (r < 0) {
            rpt_s("the iPhone closed the connection");
            rpt_nl();
            return 0;
        }
        n += (u32)r;
        if (all == 4 && n == 4) {
            all += be32(p);
            if (all <= 4 || all > sizeof answer_text - 1) {
                rpt_s("answer has a bad length");
                rpt_nl();
                return 0;
            }
        }
    }
    answer_text[n] = 0;
    memmove(answer_text, answer_text + 4, n - 3);
    if (!strstr(answer_text, "<plist")) {
        rpt_s("answer is not XML");
        rpt_nl();
        return 0;
    }
    return 1;
}

static const char *value(const char *key, u32 *n) {
    const char *p = answer_text, *e;
    u32 k = strlen(key);
    *n = 0;
    while ((p = strstr(p, "<key>"))) {
        p += 5;
        if (strncmp(p, key, k) || strncmp(p + k, "</key>", 6)) {
            continue;
        }
        p += k + 6;
        while (*p == ' ' || *p == '\n' || *p == '\t' || *p == '\r') {
            ++p;
        }
        if (!strncmp(p, "<true/>", 7)) {
            *n = 4;
            return "true";
        }
        if (*p != '<' || !(p = strchr(p, '>')) || p[-1] == '/' || !(e = strstr(++p, "</"))) {
            return NULL;
        }
        *n = (u32)(e - p);
        return p;
    }
    return NULL;
}

static int is(const char *v, u32 n, const char *w) {
    return v && n == strlen(w) && !strncmp(v, w, n);
}

static int refused(const char *what) {
    u32 n;
    const char *v = value("Error", &n);
    if (!v) {
        return 0;
    }
    rpt_s(what);
    rpt_s(" refused: ");
    clean((const u8 *)v, n);
    rpt_nl();
    return 1;
}

// Reads a base64 value: spaces and line ends are left out first, the library is strict about them.
static u32 data_value(const char *key, u8 *out, u32 max) {
    static u8 t[4096];
    u32 n, i, k = 0;
    size_t m = 0;
    const char *v = value(key, &n);
    for (i = 0; v && i < n; ++i) {
        if (v[i] > ' ') {
            if (k == sizeof t) {
                return 0;
            }
            t[k++] = (u8)v[i];
        }
    }
    return k && !mbedtls_base64_decode(out, max, &m, t, k) ? m : 0;
}

// The iPhone shows "Trust This Computer?". Until the answer it says so on every request, so we ask once a second.
static const char *pair(Stream *s) {
    static u8 pem[1200], crt[2048];
    static mbedtls_x509write_cert w;
    mbedtls_pk_context pub;
    u32 n, t0, said = 0;
    int e, len;
    const char *v;
    u8 one = 1;
    ask("GetValue");
    a_str("Key", "DevicePublicKey", 15);
    if (!answer(s) || refused("the iPhone's key")) {
        return "no key";
    }
    n = data_value("Value", pem, sizeof pem - 1);
    pem[n] = 0;
    mbedtls_pk_init(&pub);
    if (!n || (e = mbedtls_pk_parse_public_key(&pub, pem, n + 1))) {
        err("the iPhone's key is unreadable", n ? e : 0);
        return "no key";
    }
    if ((len = mbedtls_pk_write_pubkey_der(&pub, crt, sizeof crt)) <= 0 || (u32)len > sizeof phone_key) {
        return "no key";
    }
    memcpy(phone_key, crt + sizeof crt - len, (u32)len);
    phone_key_length = (u32)len;
    rpt_s("iPhone key: RSA, ");
    rpt_u(mbedtls_pk_get_bitlen(&pub));
    rpt_s(" bits");
    rpt_nl();
    mbedtls_x509write_crt_init(&w);
    mbedtls_x509write_crt_set_version(&w, MBEDTLS_X509_CRT_VERSION_3);
    mbedtls_x509write_crt_set_md_alg(&w, MBEDTLS_MD_SHA256);
    mbedtls_x509write_crt_set_subject_key(&w, &pub);
    mbedtls_x509write_crt_set_issuer_key(&w, &rootkey);
    t0 = GetTickCount();
    e = mbedtls_x509write_crt_set_serial_raw(&w, &one, 1);
    if (!e) {
        e = mbedtls_x509write_crt_set_validity(&w, "20200101000000", "20400101000000");
    }
    if (!e) {
        e = mbedtls_x509write_crt_set_basic_constraints(&w, 0, -1);
    }
    if (!e) {
        e = mbedtls_x509write_crt_set_key_usage(&w,
                                                MBEDTLS_X509_KU_DIGITAL_SIGNATURE | MBEDTLS_X509_KU_KEY_ENCIPHERMENT);
    }
    if (!e) {
        e = mbedtls_x509write_crt_set_subject_key_identifier(&w);
    }
    len = e ? e : mbedtls_x509write_crt_der(&w, crt, sizeof crt, mbedtls_ctr_drbg_random, &rng);
    mbedtls_x509write_crt_free(&w);
    mbedtls_pk_free(&pub);
    if (len <= 0) {
        err("certificate for the iPhone", len);
        return "no certificate";
    }
    rpt_s("certificate for the iPhone made, ");
    rpt_u(GetTickCount() - t0);
    rpt_s(" ms");
    rpt_nl();
    for (t0 = GetTickCount();; Sleep(1000)) {
        ask("Pair");
        a_str("HostName", "Car", 3);
        a_s("<key>PairRecord</key><dict>");
        a_cert("DeviceCertificate", crt + sizeof crt - len, (u32)len);
        a_cert("HostCertificate", id_hostcrt.p, id_hostcrt.n);
        a_cert("RootCertificate", id_rootcrt.p, id_rootcrt.n);
        a_str("HostID", (const char *)id_host.p, id_host.n);
        a_str("SystemBUID", (const char *)id_buid.p, id_buid.n);
        a_s("</dict>");
        a_str("ProtocolVersion", "2", 1);
        a_s("<key>PairingOptions</key><dict><key>ExtendedPairingErrors</key><true/></dict>");
        if (!answer(s)) {
            return "ended";
        }
        v = value("Error", &n);
        if (!v) {
            rpt_s("PAIRED");
            rpt_nl();
            new_pairing = 1;
            return NULL;
        }
        if (!is(v, n, "PairingDialogResponsePending") && !is(v, n, "PasswordProtected")) {
            refused("pairing");
            return is(v, n, "UserDeniedPairing") ? "denied" : "refused";
        }
        if (!said) {
            said = 1;
            rpt_s("waiting for the answer on the iPhone: ");
            clean((const u8 *)v, n);
            rpt_nl();
        }
        if (TRUST_LATE(t0)) {
            rpt_s("no answer on the iPhone in time");
            rpt_nl();
            return "no tap";
        }
    }
}

// 1 = encrypted session, 0 = failed, -1 = the iPhone does not know us, so pairing is needed
static int session(Stream *s) {
    u32 n;
    const char *v;
    ask("StartSession");
    a_str("HostID", (const char *)id_host.p, id_host.n);
    a_str("SystemBUID", (const char *)id_buid.p, id_buid.n);
    if (!answer(s)) {
        return 0;
    }
    v = value("Error", &n);
    if (is(v, n, "InvalidHostID")) {
        return -1;
    }
    if (refused("the session")) {
        return 0;
    }
    if (!is(value("EnableSessionSSL", &n), n, "true")) {
        rpt_s("the iPhone wants no encryption, stopped");
        rpt_nl();
        return 0;
    }
    return tls_start(s);
}

static int service(Stream *lock, Stream *s, const char *name) {
    u32 n, i, port = 0;
    const char *v;
    ask("StartService");
    a_str("Service", name, strlen(name));
    if (!answer(lock) || refused(name)) {
        return 0;
    }
    v = value("Port", &n);
    for (i = 0; v && i < n && v[i] >= '0' && v[i] <= '9' && port < 65536; ++i) {
        port = port * 10 + (u32)(v[i] - '0');
    }
    if (!port || port > 65535) {
        rpt_s("the service has no port");
        rpt_nl();
        return 0;
    }
    v = value("EnableServiceSSL", &n);
    i = is(v, n, "true");
    if (!(s->c = conn_open(port))) {
        return 0;
    }
    return !i || tls_start(s);
}
