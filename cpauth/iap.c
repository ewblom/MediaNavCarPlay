// iAP2 on the CarPlay control service: link start, identification, authentication.
//
// Part of cplive.c. The report names messages and sizes only. Contents can hold names or addresses of the phone, so
// they are never written.
//
// Based on the wired link of DiPlay, Copyright (c) DiPlay contributors, and xcertplay, Copyright (c) its authors (both
// GPL-3.0); written anew in C and changed for this unit in 2026.
// Copyright (c) 2026 ewblom. Licence: GPL-3.0, see the file LICENSE. Sources of others: THIRD_PARTY_NOTICES.md.

#define F_SYN 0x80
#define F_ACK 0x40
#define F_RST 0x10

// how far it got
enum {
    A_NONE,
    A_LINK,
    A_IDENT,
    A_CERT,
    A_CHALLENGE,
    A_SIGNED,
    A_OK,
    A_FAILED,
    A_REJECTED
};

static struct {
    u32 rx_n, msg_n, max_len;
    u8 up, dead, seq, last, acks, window, synack_seq, have_peer, data_seen;
} iap_link;

static u8 receive_buffer[70000], message_buffer[70000], out_buffer[4096];
static u32 out_length;
static int run_stage, carplay_offered, retried;
static u16 omit_ids[32];
static u32 omit_count;
static u8 challenge[CHALLENGE_LEN];
static u32 signature_length;
static Stream *iap_stream;

static u8 csum(const u8 *p, u32 n) {
    u8 s = 0;
    while (n--) {
        s = (u8)(s + *p++);
    }
    return (u8)-s;
}

static int frame(u8 ctrl, u8 session, const u8 *data, u32 n) {
    static u8 f[4096 + 16];
    u32 all = 9 + (n ? n + 1 : 0);
    if (n > 4096) {
        return 0;
    }
    f[0] = 0xFF;
    f[1] = 0x5A;
    put16(f + 2, all);
    f[4] = ctrl;
    f[5] = iap_link.seq;
    f[6] = ctrl & F_SYN ? 0 : iap_link.last;
    f[7] = session;
    f[8] = csum(f, 8);
    if (n) {
        memcpy(f + 9, data, n);
        f[9 + n] = csum(data, n);
    }
    return stream_write(iap_stream, f, all);
}

static int link_syn(void) {
    static const u8 SYN[19] = {1, 4, 0xFF, 0xFF, 0, 0, 0, 0, 0, 0, 10, 0, 2, 11, 2, 1, 12, 1, 2};
    return frame(F_SYN, 0, SYN, sizeof SYN);
}

// ---- control messages: 40 40, length, number, then parameters (length, number, data) --------------------------------
static void m_begin(u32 id) {
    out_buffer[0] = out_buffer[1] = 0x40;
    put16(out_buffer + 4, id);
    out_length = 6;
}

static void m_param(u32 id, const void *d, u32 n) {
    if (out_length + n + 4 > sizeof out_buffer) {
        iap_link.dead = 1;
        return;
    }
    put16(out_buffer + out_length, n + 4);
    put16(out_buffer + out_length + 2, id);
    if (n) {
        memcpy(out_buffer + out_length + 4, d, n);
    }
    out_length += n + 4;
}

static void m_text(u32 id, const char *s) {
    m_param(id, s, strlen(s) + 1);
}

static u32 m_group(u32 id) {
    u32 at = out_length;
    m_param(id, NULL, 0);
    return at;
}

static void m_end(u32 at) {
    put16(out_buffer + at, out_length - at);
}

static int m_send(void) {
    u32 i, k, limit = iap_link.max_len > 4096 + 10 ? 4096 : iap_link.max_len - 10;
    if (iap_link.dead) {
        return 0;
    }
    put16(out_buffer + 2, out_length);
    rpt_s("unit -> ");
    rpt_x(be16(out_buffer + 4));
    rpt_s(", ");
    rpt_u(out_length);
    rpt_s(" bytes");
    rpt_nl();
    for (i = 0; i < out_length; i += k) {
        k = out_length - i > limit ? limit : out_length - i;
        ++iap_link.seq;
        if (!frame(F_ACK, 10, out_buffer + i, k)) {
            return 0;
        }
    }
    return 1;
}

static void m_ids(u32 id, const u16 *v, u32 n) {
    u8 b[64];
    u32 i, j, k = 0;
    for (i = 0; i < n; ++i) {
        for (j = 0; j < omit_count && omit_ids[j] != v[i]; ++j) {
        }
        if (j == omit_count) {
            put16(b + k, v[i]);
            k += 2;
        }
    }
    m_param(id, b, k);
}

static int identify(void) {
    static const u16 SENT[] = {0xAA01, 0xAA03, 0x5000, 0x5002, 0x5200, 0x5203, 0xAE00,
                               0xAE02, 0x4157, 0x4159, 0x4154, 0x4156, 0xAE03, 0x4301};
    static const u16 WANTED_MESSAGES[] = {0xAA00, 0xAA02, 0xAA04, 0xAA05, 0xEA00, 0xEA01, 0x5001,
                                          0x5201, 0x5202, 0x5204, 0xAE01, 0x4158, 0x4155, 0x4300};
    static const u8 B0 = 0, B1 = 1, B2 = 2, USB_INTERFACE = 3;
    static const u8 W0[2] = {0, 0}, W8[2] = {0, 8}, W20[2] = {0, 20}, W42[2] = {0, 42}, W64[2] = {0, 64};
    u32 g;
    m_begin(0x1D01);
    // ids and order as the bench, accepted by the iPhone; the names are new
    m_text(0, "Car");
    m_text(1, "HeadUnit1");
    m_text(2, "DIY");
    m_text(3, "0001");
    m_text(4, "0.2");
    m_text(5, "1");
    m_ids(6, SENT, sizeof SENT / 2);
    m_ids(7, WANTED_MESSAGES, sizeof WANTED_MESSAGES / 2);
    m_param(8, &B2, 1);
    m_param(9, W20, 2);
    g = m_group(10);
    m_param(0, &B1, 1);
    m_text(1, "local.headunit");
    m_param(2, &B0, 1);
    m_end(g);
    m_text(12, "en");
    m_text(13, "en");
    g = m_group(16);
    m_param(0, W0, 2);
    m_text(1, "USBHostTransport");
    m_param(2, NULL, 0);
    m_param(3, &USB_INTERFACE, 1);
    m_param(4, NULL, 0);
    m_end(g);
    g = m_group(30);
    m_param(0, W42, 2);
    m_text(1, "RouteGuidance");
    m_param(2, W64, 2);
    m_param(4, W64, 2);
    m_param(6, W8, 2);
    m_param(7, W64, 2);
    m_param(8, W8, 2);
    m_end(g);
    return m_send();
}

// Next parameter of a message body. Returns 0 at the end or when it is malformed.
static int next_param(const u8 **p, u32 *left, u32 *id, const u8 **d, u32 *n) {
    u32 k;
    if (*left < 4 || (k = be16(*p)) < 4 || k > *left) {
        return 0;
    }
    *id = be16(*p + 2);
    *d = *p + 4;
    *n = k - 4;
    *p += k;
    *left -= k;
    return 1;
}

static const char *m_name(u32 id) {
    switch (id) {
    case 0x1D00:
        return "asks who we are";
    case 0x1D02:
        return "IDENTIFICATION ACCEPTED";
    case 0x1D03:
        return "identification rejected";
    case 0xAA00:
        return "asks for the certificate";
    case 0xAA02:
        return "certificate accepted, sends a challenge";
    case 0xAA04:
        return "AUTHENTICATION FAILED";
    case 0xAA05:
        return "AUTHENTICATION SUCCEEDED";
    case 0x4300:
        return "CARPLAY AVAILABLE";
    default:
        break;
    }
    return "other message";
}

// The iPhone lists messages it does not know. If that is all it dislikes, the identification is sent once more without
// them.
static int rejected(const u8 *p, u32 left) {
    u32 id, n, i, v, ok = 1;
    const u8 *d;
    while (next_param(&p, &left, &id, &d, &n)) {
        rpt_s("  rejected parameter ");
        rpt_u(id);
        rpt_nl();
        if (id != 6 && id != 7) {
            ok = 0;
        } else {
            for (i = 0; i + 1 < n; i += 2) {
                v = be16(d + i);
                if (v >> 8 == 0xAA) {
                    ok = 0;
                }
                if (omit_count < 32) {
                    omit_ids[omit_count++] = (u16)v;
                }
            }
        }
    }
    if (!ok || !omit_count || retried) {
        run_stage = A_REJECTED;
        return 0;
    }
    retried = 1;
    return identify();
}

static int message(u32 id, const u8 *p, u32 left) {
    const u8 *q = p, *d;
    u32 l = left, pid, n;
    rpt_s("iPhone -> ");
    rpt_x(id);
    rpt_s(" ");
    rpt_s(m_name(id));
    while (next_param(&q, &l, &pid, &d, &n)) {
        rpt_s(", p");
        rpt_u(pid);
        rpt_s(" ");
        rpt_u(n);
        rpt_s(" bytes");
    }
    if (l) {
        rpt_s(", malformed");
    }
    rpt_nl();
    switch (id) {
    case 0x1D00:
        return identify();
    case 0x1D02:
        run_stage = A_IDENT;
        return 1;
    case 0x1D03:
        return rejected(p, left);
    case 0xAA00:
        run_stage = A_CERT;
        m_begin(0xAA01);
        m_param(0, cert, cert_length);
        return m_send();
    case 0xAA02:
        run_stage = A_CHALLENGE;
        while (next_param(&p, &left, &pid, &d, &n)) {
            if (pid == 0) {
                if (n != CHALLENGE_LEN) {
                    rpt_s("the challenge has another length than this chip signs");
                    rpt_nl();
                    return 0;
                }
                memcpy(challenge, d, n);
                signature_length = chip_sign(challenge);
                if (!signature_length) {
                    return 0;
                }
                run_stage = A_SIGNED;
                m_begin(0xAA03);
                m_param(0, signature, signature_length);
                return m_send();
            }
        }
        return 0;
    case 0xAA04:
        // to check on the PC
        if (run_stage == A_SIGNED) {
            rpt_s("challenge ");
            rpt_b(challenge, CHALLENGE_LEN);
            rpt_nl();
            rpt_s("signature ");
            rpt_b(signature, signature_length);
            rpt_nl();
        }
        run_stage = A_FAILED;
        return 0;
    case 0xAA05:
        run_stage = A_OK;
        return 1;
    case 0x4300:
        carplay_offered = 1;
        return ON_OFFER(p, left);
    default:
        break;
    }
    return 1;
}

static int control(const u8 *d, u32 n) {
    u32 at = 0, len, i;
    if (n > sizeof message_buffer - iap_link.msg_n) {
        rpt_s("control message too long");
        rpt_nl();
        return 0;
    }
    memcpy(message_buffer + iap_link.msg_n, d, n);
    iap_link.msg_n += n;
    while (iap_link.msg_n - at >= 6) {
        len = be16(message_buffer + at + 2);
        if (message_buffer[at] != 0x40 || message_buffer[at + 1] != 0x40 || len < 6) {
            ++at;
            continue;
        }
        if (iap_link.msg_n - at < len) {
            break;
        }
        if (!message(be16(message_buffer + at + 4), message_buffer + at + 6, len - 6)) {
            return 0;
        }
        at += len;
    }
    for (i = at; i < iap_link.msg_n; ++i) {
        message_buffer[i - at] = message_buffer[i];
    }
    iap_link.msg_n -= at;
    return 1;
}

static int link_frame(const u8 *f, u32 all) {
    u8 ctrl = f[4], seq = f[5];
    u32 n = all > 9 ? all - 10 : 0, d;
    const u8 *p = f + 9;
    if (all > 9 && csum(p, n) != p[n]) {
        rpt_s("link: bad checksum, packet dropped");
        rpt_nl();
        return 1;
    }
    if (ctrl & F_RST) {
        rpt_s("link: reset by the iPhone");
        rpt_nl();
        return 0;
    }
    if (ctrl & F_SYN) {
        if (n < 10 || p[0] != 1) {
            return 1;
        }
        // a repeated answer is confirmed again
        if (iap_link.up) {
            return iap_link.data_seen || seq != iap_link.synack_seq || frame(F_ACK, 0, NULL, 0);
        }
        iap_link.max_len = be16(p + 2);
        iap_link.window = p[1];
        iap_link.acks = p[9];
        iap_link.synack_seq = iap_link.last = seq;
        iap_link.have_peer = 1;
        if (iap_link.max_len < 64) {
            rpt_s("link: packet size too small");
            rpt_nl();
            return 0;
        }
        if (!frame(F_ACK, 0, NULL, 0)) {
            return 0;
        }
    }
    if ((ctrl & F_ACK) && !iap_link.up && iap_link.have_peer) {
        iap_link.up = 1;
        run_stage = A_LINK;
        rpt_s("iAP2 link is up");
        rpt_nl();
    }
    if (ctrl == F_ACK && all > 9 && iap_link.up) {
        d = (u8)(seq - iap_link.last);
        if (d != 1) {
            if (d) {
                rpt_s("link: packet out of order, dropped");
                rpt_nl();
            }
            return !iap_link.acks || frame(F_ACK, 0, NULL, 0);
        }
        iap_link.last = seq;
        iap_link.data_seen = 1;
        if (iap_link.acks && !frame(F_ACK, 0, NULL, 0)) {
            return 0;
        }
        if (f[7] == 10) {
            return control(p, n);
        }
    }
    return 1;
}

static int link_feed(void) {
    u32 at = 0, len, i;
    int ok = 1;
    while (ok && iap_link.rx_n - at >= 9) {
        // also skips the start mark that the iPhone sends back
        if (receive_buffer[at] != 0xFF || receive_buffer[at + 1] != 0x5A ||
            csum(receive_buffer + at, 8) != receive_buffer[at + 8]) {
            ++at;
            continue;
        }
        len = be16(receive_buffer + at + 2);
        if (len < 9) {
            ++at;
            continue;
        }
        if (iap_link.rx_n - at < len) {
            break;
        }
        ok = link_frame(receive_buffer + at, len);
        at += len;
    }
    for (i = at; i < iap_link.rx_n; ++i) {
        receive_buffer[i - at] = receive_buffer[i];
    }
    iap_link.rx_n -= at;
    return ok;
}

static u32 iap_t0, iap_syn, iap_heard;

static int iap_begin(Stream *s) {
    static const u8 MARK[6] = {0xFF, 0x55, 0x02, 0x00, 0xEE, 0x10};
    memset(&iap_link, 0, sizeof iap_link);
    iap_link.seq = 99;
    iap_stream = s;
    omit_count = 0;
    retried = 0;
    iap_t0 = iap_syn = iap_heard = GetTickCount();
    return stream_write(s, MARK, 6) && link_syn();
}

// Handles what has come. 0 = the link has ended
static int iap_step(u32 wait) {
    int r = stream_read(iap_stream, receive_buffer + iap_link.rx_n, sizeof receive_buffer - iap_link.rx_n, wait);
    u32 now = GetTickCount();
    if (r < 0) {
        rpt_s("the iPhone closed the CarPlay service");
        rpt_nl();
        return 0;
    }
    if (r > 0) {
        iap_link.rx_n += (u32)r;
        iap_heard = now;
        if (!link_feed()) {
            return 0;
        }
    }
    if (!iap_link.up && now - iap_syn >= 500) {
        iap_syn = now;
        if (!link_syn()) {
            return 0;
        }
    }
    if (!iap_link.up && now - iap_t0 > 10000) {
        rpt_s("no answer to the link start");
        rpt_nl();
        return 0;
    }
    return 1;
}

static void iap_run(Stream *s) {
    u32 now;
    if (!iap_begin(s)) {
        return;
    }
    while (iap_step(250)) {
        now = GetTickCount();
        // listens a little longer for what comes next
        if (run_stage == A_OK && now - iap_heard > IAP_LISTEN) {
            return;
        }
        if (now - iap_heard > 10000 || now - iap_t0 > 40000) {
            if (run_stage != A_OK) {
                rpt_s("the iPhone went quiet");
                rpt_nl();
            }
            return;
        }
    }
}
