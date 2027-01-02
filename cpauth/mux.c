// usbmux version 2: several TCP-like connections to the iPhone over the one pair of USB pipes that cplay.dll offers.
//
// Part of cplive.c. One thread, nothing in the background: whoever waits for data calls mux_pump(). Packet: protocol,
// length, mark, two counters (16 bytes, big endian), for connections then a 20-byte TCP header. The mark is 0xfeedface
// from us and 0xfaceface from the iPhone. usbmuxd never checks it; here it only helps to find the start of a packet.
//
// Copyright (c) 2026 ewblom. Licence: GPL-3.0, see the file LICENSE. Sources of others: THIRD_PARTY_NOTICES.md.

#define CONNS  3
#define WINDOW 131072u // what the iPhone may send before we acknowledge it
#define CHUNK  8192u
#define WEAK   8u
#define TH_SYN 2
#define TH_RST 4
#define TH_PSH 8
#define TH_ACK 16

typedef struct {
    u8 used, up, closed;
    u16 sport, dport;
    u32 tx_seq, tx_ack, rx_ack, rx_win, head, n;
    u8 *in;
    // places in the stream, counted from its start
    u32 taken, weak[WEAK], weak_n;
} Conn;

static Conn connections[CONNS];
static u8 connection_input[CONNS][WINDOW], packet[65536 + CPL_BUF], send_buffer[CPL_BUF];

static struct {
    u32 n;
    u16 tx_seq, rx_seq, sport;
    u8 version, dead, odd;
} mux;

// The USB driver of the unit sometimes damages one byte, always the same one: the first after the last whole word of a
// transfer. So a transfer of whole words is safe. This points to that byte of the last transfer, NULL if it has none.
// shortcut: forgotten when a packet needs a second transfer, matters only for packets above 16 KB
static const u8 *weak_byte;

static u32 be32(const u8 *p) {
    return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3];
}

static u32 be16(const u8 *p) {
    return (u32)p[0] << 8 | p[1];
}

static void put32(u8 *p, u32 v) {
    p[0] = (u8)(v >> 24);
    p[1] = (u8)(v >> 16);
    p[2] = (u8)(v >> 8);
    p[3] = (u8)v;
}

static void put16(u8 *p, u32 v) {
    p[0] = (u8)(v >> 8);
    p[1] = (u8)v;
}

static int marked(const u8 *p) {
    u32 m = be32(p + 8), n = be32(p + 4);
    return (m == 0xfaceface || m == 0xfeedface) && n >= 16 && n <= 65536;
}

static int mux_die(const char *why) {
    if (!mux.dead) {
        mux.dead = 1;
        rpt_s("USB link ended: ");
        rpt_s(why);
        rpt_s(", error ");
        rpt_u(GetLastError());
        rpt_nl();
    }
    return 0;
}

static int mux_send(u32 proto, const u8 *head, u32 hn, const u8 *data, u32 n) {
    u32 h = mux.version ? 16 : 8, all = h + hn + n;
    DWORD got;
    if (mux.dead) {
        return 0;
    }
    if (all > sizeof send_buffer) {
        return mux_die("own packet too large");
    }
    put32(send_buffer, proto);
    put32(send_buffer + 4, all);
    if (mux.version) {
        if (proto == 2) {
            mux.tx_seq = 0;
            mux.rx_seq = 0xFFFF;
        }
        put32(send_buffer + 8, 0xfeedface);
        put16(send_buffer + 12, mux.tx_seq);
        put16(send_buffer + 14, mux.rx_seq);
        ++mux.tx_seq;
    }
    if (hn) {
        memcpy(send_buffer + h, head, hn);
    }
    if (n) {
        memcpy(send_buffer + h + hn, data, n);
    }
    if (!io(CPL_WRITE, CPL_MUX, 0, send_buffer, all, &got) || got != all) {
        return mux_die("sending failed");
    }
    // marks the end of the packet
    if (all % 512 == 0 && !io(CPL_WRITE, CPL_MUX, 0, send_buffer, 0, &got)) {
        return mux_die("sending failed");
    }
    return 1;
}

static int tcp_send(Conn *c, u8 flags, const u8 *data, u32 n) {
    u8 h[20];
    memset(h, 0, sizeof h);
    put16(h, c->sport);
    put16(h + 2, c->dport);
    put32(h + 4, c->tx_seq);
    put32(h + 8, c->tx_ack);
    h[12] = 5 << 4;
    h[13] = flags;
    put16(h + 14, (WINDOW - c->n) >> 8);
    return mux_send(6, h, sizeof h, data, n);
}

static void tcp_input(const u8 *h, u32 all) {
    u32 i, off = (u32)(h[12] >> 4) * 4, n, k, tail;
    u8 f = h[13];
    Conn *c = NULL;
    u16 s = (u16)be16(h + 2), d = (u16)be16(h);
    if (off < 20 || off > all) {
        mux_die("bad TCP header");
        return;
    }
    n = all - off;
    for (i = 0; i < CONNS; ++i) {
        if (connections[i].used && connections[i].sport == s && connections[i].dport == d) {
            c = &connections[i];
        }
    }
    if (!c) {
        if (!(f & TH_RST)) {
            Conn t;
            memset(&t, 0, sizeof t);
            t.sport = s;
            t.dport = d;
            t.tx_ack = be32(h + 4);
            tcp_send(&t, TH_RST, NULL, 0);
        }
        return;
    }
    if (f & TH_RST) {
        c->closed = 1;
        return;
    }
    c->rx_ack = be32(h + 8);
    c->rx_win = be16(h + 14) << 8;
    if (!c->up) {
        if (f != (TH_SYN | TH_ACK)) {
            c->closed = 1;
            return;
        }
        ++c->tx_seq;
        c->tx_ack = be32(h + 4) + 1;
        c->up = 1;
        tcp_send(c, TH_ACK, NULL, 0);
        return;
    }
    if (n && !c->closed) {
        // USB loses nothing, and TLS would notice
        if (be32(h + 4) != c->tx_ack && !mux.odd) {
            mux.odd = 1;
            rpt_s("note: the iPhone counts its data differently, off by ");
            rpt_u(be32(h + 4) - c->tx_ack);
            rpt_nl();
        }
        if (n > WINDOW - c->n) {
            mux_die("iPhone ignores the window");
            return;
        }
        if (weak_byte >= h + off && weak_byte < h + all) {
            c->weak[c->weak_n++ % WEAK] = c->taken + c->n + (u32)(weak_byte - h - off);
        }
        for (h += off, tail = (c->head + c->n) % WINDOW, i = 0; i < n; i += k, tail = 0) {
            k = n - i;
            if (k > WINDOW - tail) {
                k = WINDOW - tail;
            }
            memcpy(c->in + tail, h + i, k);
        }
        c->n += n;
        c->tx_ack += n;
        tcp_send(c, TH_ACK, NULL, 0);
    }
    if ((f & ~TH_PSH) != TH_ACK) {
        c->closed = 1;
    }
}

static void clean(const u8 *p, u32 n) {
    u32 i;
    for (i = 0; i < n && i < 80; ++i) {
        rpt_c(p[i] >= 32 && p[i] < 127 ? (char)p[i] : '.');
    }
}

static void mux_packet(const u8 *p, u32 n) {
    u32 proto = be32(p), h = mux.version ? 16 : 8;
    if (n < h) {
        mux_die("packet too short");
        return;
    }
    if (mux.version) {
        mux.rx_seq = (u16)be16(p + 14);
    } else if (proto) {
        return; // left over from an earlier session
    }
    p += h;
    n -= h;
    if (proto == 0) {
        if (!mux.version && n >= 8) {
            mux.version = be32(p) == 2 ? 2 : 0xFF;
        }
    } else if (proto == 1) {
        if (n && p[0] == 3) {
            rpt_s("iPhone reports on usbmux: ");
            clean(p + 1, n - 1);
            rpt_nl();
        }
    } else if (proto == 6) {
        if (n < 20) {
            mux_die("bad TCP packet");
        } else {
            tcp_input(p, n);
        }
    }
}

// Fetches one USB transfer and handles all packets that are complete. 1 = something came, 0 = nothing yet, -1 = link is
// dead
static int mux_pump(u32 wait) {
    DWORD got = 0;
    u32 at = 0, len;
    if (mux.dead) {
        return -1;
    }
    if (!io(CPL_READ, CPL_MUX, wait, packet + mux.n, CPL_BUF, &got)) {
        if (GetLastError() == 1460) {
            return 0;
        }
        mux_die("receiving failed");
        return -1;
    }
    weak_byte = got & 3 ? packet + mux.n + (got & ~3u) : NULL;
    mux.n += got;
    while (!mux.dead && mux.n - at >= 8) {
        if (mux.version) {
            if (mux.n - at < 16) {
                break;
            }
            // newer iPhones are said to add 4 bytes to some answers
            if (!marked(packet + at)) {
                if (mux.n - at < 20) {
                    break;
                }
                if (marked(packet + at + 4)) {
                    at += 4;
                    continue;
                }
                rpt_s("unexpected packet header:");
                for (len = 0; len < 20; len += 4) {
                    rpt_s(" ");
                    rpt_x(be32(packet + at + len));
                }
                rpt_nl();
                mux_die("unknown packet");
                break;
            }
        }
        len = be32(packet + at + 4);
        if (len < 8 || len > 65536) {
            mux_die("bad packet length");
            break;
        }
        if (mux.n - at < len) {
            break;
        }
        mux_packet(packet + at, len);
        at += len;
    }
    if (at) {
        u32 i;
        for (i = at; i < mux.n; ++i) {
            packet[i - at] = packet[i];
        }
        mux.n -= at;
    }
    return mux.dead ? -1 : 1;
}

static int mux_start(void) {
    static const u8 HELLO[12] = {0, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0};
    static const u8 SEVEN = 7;
    u32 t0 = GetTickCount(), i;
    memset(&mux, 0, sizeof mux);
    memset(connections, 0, sizeof connections);
    mux.sport = 1;
    for (i = 0; i < CONNS; ++i) {
        connections[i].in = connection_input[i];
    }
    if (!mux_send(0, HELLO, sizeof HELLO, NULL, 0)) {
        return 0;
    }
    while (!mux.version) {
        if (GetTickCount() - t0 > 5000) {
            return mux_die("no answer to the version");
        }
        if (mux_pump(500) < 0) {
            return 0;
        }
    }
    if (mux.version != 2) {
        return mux_die("other usbmux version");
    }
    return mux_send(2, NULL, 0, &SEVEN, 1);
}

static Conn *conn_open(u32 port) {
    u32 i, t0 = GetTickCount();
    Conn *c = NULL;
    u8 *in;
    for (i = 0; i < CONNS; ++i) {
        if (!connections[i].used) {
            c = &connections[i];
            break;
        }
    }
    if (!c) {
        return NULL;
    }
    in = c->in;
    memset(c, 0, sizeof *c);
    c->in = in;
    c->used = 1;
    c->sport = mux.sport++;
    c->dport = (u16)port;
    if (!tcp_send(c, TH_SYN, NULL, 0)) {
        return NULL;
    }
    while (!c->up && !c->closed && GetTickCount() - t0 < 8000) {
        if (mux_pump(500) < 0) {
            return NULL;
        }
    }
    if (c->up && !c->closed) {
        return c;
    }
    rpt_s(c->closed ? "the iPhone refused the connection" : "the iPhone did not answer the connection");
    rpt_nl();
    c->used = 0;
    return NULL;
}

static void conn_close(Conn *c) {
    if (c && c->used) {
        if (!c->closed && !mux.dead) {
            tcp_send(c, TH_RST, NULL, 0);
        }
        c->used = 0;
    }
}

static int conn_write(Conn *c, const u8 *p, u32 n) {
    u32 t0 = GetTickCount(), sent, k;
    while (n) {
        if (c->closed || mux.dead) {
            return 0;
        }
        sent = c->tx_seq - c->rx_ack;
        k = c->rx_win > sent ? c->rx_win - sent : 0;
        if (!k) {
            if (GetTickCount() - t0 > 10000) {
                return mux_die("the iPhone takes no more data");
            }
            if (mux_pump(500) < 0) {
                return 0;
            }
            continue;
        }
        if (k > n) {
            k = n;
        }
        if (k > CHUNK) {
            k = CHUNK;
        }
        if (!tcp_send(c, TH_ACK, p, k)) {
            return 0;
        }
        c->tx_seq += k;
        p += k;
        n -= k;
        t0 = GetTickCount();
    }
    return 1;
}

// >0 bytes, 0 = nothing within the time, -1 = closed or dead
static int conn_read(Conn *c, u8 *p, u32 n, u32 wait) {
    u32 t0 = GetTickCount(), used, k, was;
    int r;
    while (!c->n) {
        if (c->closed) {
            return -1;
        }
        used = GetTickCount() - t0;
        if (used > wait) {
            return 0;
        }
        if ((r = mux_pump(wait - used > 1000 ? 1000 : wait - used)) < 0) {
            return -1;
        }
        if (!r && !wait) {
            return 0; // only a look, no waiting
        }
    }
    was = c->n;
    if (n > c->n) {
        n = c->n;
    }
    k = WINDOW - c->head;
    if (k > n) {
        k = n;
    }
    memcpy(p, c->in + c->head, k);
    if (n > k) {
        memcpy(p + k, c->in, n - k);
    }
    c->head = (c->head + n) % WINDOW;
    c->n -= n;
    c->taken += n;
    // there is room again
    if (was > WINDOW / 2 && c->n <= WINDOW / 2 && !c->closed) {
        tcp_send(c, TH_ACK, NULL, 0);
    }
    return (int)n;
}
