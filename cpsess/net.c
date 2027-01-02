// The network over USB: NCM blocks, Ethernet, IPv6 with one link-local address, ICMPv6, UDP and a small TCP server.
//
// Part of cplive.c. The iPhone opens all connections. Everything runs in one thread, except net_tx: a write waits up to
// 1 second while the iPhone does not take data yet, so a second thread does the writing and nothing else. It never
// touches the report. The report counts packets by kind. It never holds an address.
//
// Copyright (c) 2026 ewblom. Licence: GPL-3.0, see the file LICENSE. Sources of others: THIRD_PARTY_NOTICES.md.

#define FRAME   1536u
#define TXQ     64u
#define TCPS    12
#define TCP_TX  24576u
#define TCP_WIN 65535u
// the video: only two or three pictures may be on their way
#define WINDOW_OF(c) ((c)->lport == 7100 ? 24576u : TCP_WIN)
#define MSS          1440u

enum {
    T_FREE,
    T_SYN,
    T_UP,
    T_END
};

typedef struct {
    u8 state, ack, app, held, hole, opened, mac[6], ip[16];
    u16 lport, pport;
    u32 rcv, una, nxt, wnd, mss, n, t, tries, edge, t_in, t_poke, pokes;
} Tcp;

static Tcp tcp[TCPS];
static u8 tcp_tx[TCPS][TCP_TX];

static struct {
    u8 d[FRAME];
    u32 n;
} send_queue[TXQ];

#define LATER 48 // a whole window of packets that came after a missing one

static struct {
    u8 d[FRAME];
    u32 seq, n;
    int t;
    u8 used;
} later[LATER];

static struct {
    CRITICAL_SECTION cs;
    HANDLE ev;
    volatile u32 head, n, stop;
    u8 mac[6], ip[16];
    volatile u32 tx_ok, tx_bad, tx_err, first_tx, last_tx, first_bad;
    u32 lost, div, rem, align;
} net;

// what the iPhone sent
static struct {
    u32 blocks, bad_blocks, frames, first, ns, na, rs, ra, mld, echo, tcp, udp, v4, other, badsum, repaired, gaps, kept,
        held, resent, syn_no;
    u16 no_port[6];
} net_count;

static u8 frame_buffer[FRAME], block_input[CPL_BUF];

static int air_port(u32 port); // air.c: 0 = nobody listens, otherwise the kind of connection
static void air_open(int t);
static int air_data(int t, const u8 *p, u32 n); // 0 = give up this connection
static void air_closed(int t);
static int air_full(u32 app); // 1 = this kind of connection should get nothing new for now
static void air_udp(u32 port, const u8 *p, u32 n, const u8 *mac, const u8 *ip, u32 from);

static u32 le16(const u8 *p) {
    return p[0] | (u32)p[1] << 8;
}

static void putle16(u8 *p, u32 v) {
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
}

// ---- sending --------------------------------------------------------------------------------------------------------
static u32 ntb_build(u8 *b, const u8 *frame, u32 n, u32 seq) {
    u32 ndp = (12 + net.align - 1) & ~(net.align - 1), at = ndp + 16, all;
    while (at % net.div != net.rem) {
        ++at;
    }
    memset(b, 0, at);
    memcpy(b + at, frame, n);
    all = at + n;
    if (all % 512 == 0) {
        b[all++] = 0; // so the block always ends with a short packet
    }
    memcpy(b, "NCMH", 4);
    putle16(b + 4, 12);
    putle16(b + 6, seq);
    putle16(b + 8, all);
    putle16(b + 10, ndp);
    memcpy(b + ndp, "NCM0", 4);
    putle16(b + ndp + 4, 16);
    putle16(b + ndp + 8, at);
    putle16(b + ndp + 10, n);
    return all;
}

static u32 block_number; // goes on when a session starts again over the same USB link

static DWORD net_tx(void *x) {
    static u8 b[FRAME + 2048], f[FRAME];
    u32 n, len;
    DWORD got;
    while (!net.stop) {
        EnterCriticalSection(&net.cs);
        if ((n = net.n)) {
            len = send_queue[net.head].n;
            memcpy(f, send_queue[net.head].d, len);
            net.head = (net.head + 1) % TXQ;
            --net.n;
        }
        LeaveCriticalSection(&net.cs);
        if (!n) {
            WaitForSingleObject(net.ev, 200);
            continue;
        }
        len = ntb_build(b, f, len, block_number);
        if (io(CPL_WRITE, CPL_NCM_A, 0, b, len, &got) && got == len) {
            ++block_number;
            net.last_tx = GetTickCount();
            if (!net.tx_ok) {
                net.first_tx = net.last_tx;
            }
            ++net.tx_ok;
        } else {
            net.tx_err = GetLastError();
            if (!net.tx_bad) {
                net.first_bad = GetTickCount();
            }
            ++net.tx_bad;
            if (net.tx_err == 1167) {
                return 0; // the iPhone has left
            }
            // the network is closed: only the newest frames are worth another try
            EnterCriticalSection(&net.cs);
            while (net.n > 8) {
                net.head = (net.head + 1) % TXQ;
                --net.n;
                ++net.lost;
            }
            LeaveCriticalSection(&net.cs);
        }
    }
    return 0;
}

// sends fb. When the queue is full the oldest frame goes: TCP repeats what matters
static void net_out(u32 n) {
    u32 k;
    EnterCriticalSection(&net.cs);
    if (net.n == TXQ) {
        net.head = (net.head + 1) % TXQ;
        --net.n;
        ++net.lost;
    }
    k = (net.head + net.n) % TXQ;
    memcpy(send_queue[k].d, frame_buffer, n);
    send_queue[k].n = n;
    ++net.n;
    LeaveCriticalSection(&net.cs);
    SetEvent(net.ev);
}

static u32 sum(u32 s, const u8 *p, u32 n) {
    for (; n > 1; n -= 2, p += 2) {
        s += be16(p);
    }
    if (n) {
        s += (u32)p[0] << 8;
    }
    return s;
}

static u32 l4_sum(const u8 *ip6, u32 next, const u8 *p, u32 n) {
    u32 s = sum(next + n, ip6 + 8, 32);
    s = sum(s, p, n);
    while (s >> 16) {
        s = (s & 0xFFFF) + (s >> 16);
    }
    return s ^ 0xFFFF;
}

// Sends n bytes that stand at fb + 54. ck: where in them the checksum belongs
static void ip_send(const u8 *mac, const u8 *src, const u8 *dst, u32 next, u32 hops, u32 n, u32 ck) {
    u32 s;
    u8 *h = frame_buffer + 14;
    memcpy(frame_buffer, mac, 6);
    memcpy(frame_buffer + 6, net.mac, 6);
    put16(frame_buffer + 12, 0x86DD);
    memset(h, 0, 8);
    h[0] = 0x60;
    put16(h + 4, n);
    h[6] = (u8)next;
    h[7] = (u8)hops;
    memcpy(h + 8, src, 16);
    memcpy(h + 24, dst, 16);
    put16(frame_buffer + 54 + ck, 0);
    s = l4_sum(h, next, frame_buffer + 54, n);
    if (!s && next == 17) {
        s = 0xFFFF;
    }
    put16(frame_buffer + 54 + ck, s);
    net_out(54 + n);
}

static const u8 ALL_NODES[16] = {0xFF, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1},
                ALL_ROUTERS[16] = {0xFF, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2};

static void net_na(const u8 *mac, const u8 *dst, u32 flags) {
    u8 *p = frame_buffer + 54;
    memset(p, 0, 32);
    p[0] = 136;
    p[4] = (u8)flags;
    memcpy(p + 8, net.ip, 16);
    p[24] = 2;
    p[25] = 1;
    memcpy(p + 26, net.mac, 6);
    ip_send(mac, net.ip, dst, 58, 255, 32, 2);
}

// Says on the link that we are here, as an operating system does when the network comes up.
static void net_hello(void) {
    static const u8 M1[6] = {0x33, 0x33, 0, 0, 0, 1}, M2[6] = {0x33, 0x33, 0, 0, 0, 2};
    u8 *p = frame_buffer + 54;
    net_na(M1, ALL_NODES, 0x20);
    memset(p, 0, 16);
    p[0] = 133;
    p[8] = 1;
    p[9] = 1;
    memcpy(p + 10, net.mac, 6);
    ip_send(M2, net.ip, ALL_ROUTERS, 58, 255, 16, 2);
}

static void udp_send(const u8 *mac, const u8 *ip, u32 from, u32 to, const u8 *d, u32 n) {
    u8 *p = frame_buffer + 54;
    put16(p, from);
    put16(p + 2, to);
    put16(p + 4, n + 8);
    memcpy(p + 8, d, n);
    ip_send(mac, net.ip, ip, 17, 64, n + 8, 6);
}

// ---- TCP ------------------------------------------------------------------------------------------------------------
// Reminders. Two small packets decide whether the iPhone goes on: "there is room again" and "I still wait for number
// X". When one of them gets lost, the iPhone waits for its own timer: about 5 seconds for a closed window. In runs 5, 6
// and 8 the picture was 5.4 to 6.1 s late at worst, with a window that closes hundreds of times. So as long as data
// must still come and nothing does, the same confirmation goes out again. Three equal ones also make the iPhone repeat
// a lost packet at once.
#define POKE_MS 40u
#define POKES   20u          // after that only 4 times a second
static int air_waits(int t); // air.c: 1 = we are in the middle of a picture

// how long the video stood still although more had to come
static struct {
    u32 waits, sum, most, sent, lines;
} stalls;

// the last damaged video packet, to compare it with its repetition
static struct {
    u8 d[FRAME];
    u32 n, at, block, used, seen, same;
} bad_packet;

static u32 block_length, frame_offset;
static int holes(int t);

// p: a TCP packet with a wrong checksum
static void bad_keep(const u8 *p, u32 n) {
    int t;
    for (t = 0; t < TCPS; ++t) {
        if (tcp[t].state == T_UP && (n < 4 || tcp[t].lport == be16(p + 2))) {
            tcp[t].hole = 1;
        }
    }
    if (n < 20 || n > FRAME || be16(p + 2) != 7100) {
        return;
    }
    memcpy(bad_packet.d, p, n);
    bad_packet.n = n;
    bad_packet.at = frame_offset;
    bad_packet.block = block_length;
    bad_packet.used = 1;
    ++bad_packet.seen;
}

// The same data once more, this time undamaged: which bytes were wrong? Tells whether the damage follows a pattern.
// Never shows content.
static void bad_compare(u32 seq, const u8 *p, u32 n) {
    u32 off = (u32)(bad_packet.d[12] >> 4) * 4, s = be32(bad_packet.d + 4), m, i, first = 0, last = 0, wrong = 0;
    if (!bad_packet.used || off < 20 || off >= bad_packet.n || seq - s >= bad_packet.n - off) {
        return;
    }
    m = bad_packet.n - off - (seq - s);
    if (m > n) {
        m = n;
    }
    for (i = 0; i < m; ++i) {
        if (bad_packet.d[off + (seq - s) + i] != p[i]) {
            if (!wrong++) {
                first = i;
            }
            last = i;
        }
    }
    bad_packet.used = 0;
    bad_packet.same += !wrong;
    first += off + (seq - s);
    last += off + (seq - s);
    if (stalls.lines++ >= 24) {
        return;
    }
    rpt_s("  damaged packet: ");
    rpt_u(bad_packet.n);
    rpt_s(" bytes, at ");
    rpt_u(bad_packet.at);
    rpt_s(" in a block of ");
    rpt_u(bad_packet.block);
    if (wrong) {
        rpt_s(", wrong ");
        rpt_u(wrong);
        rpt_s(" bytes from ");
        rpt_u(first);
        rpt_s(" to ");
        rpt_u(last);
    } else {
        rpt_s(", its content was right");
    }
    rpt_nl();
}

// new video data came after we had to remind the iPhone
static void waited(Tcp *c, int mid) {
    u32 ms = GetTickCount() - c->t_in;
    ++stalls.waits;
    stalls.sum += ms;
    if (ms > stalls.most) {
        stalls.most = ms;
    }
    if (ms < 300 || stalls.lines++ >= 24) {
        return;
    }
    rpt_s("  the video stood still for ");
    rpt_u(ms);
    rpt_s(" ms, ");
    rpt_u(c->pokes);
    rpt_s(" reminders");
    if (mid) {
        rpt_s(", inside a picture");
    }
    if (c->hole) {
        rpt_s(", a packet was missing");
    }
    if (c->opened) {
        rpt_s(", after a pause");
    }
    rpt_nl();
}

// How much the other side may send. When we are full the limit stays where it was: what we once allowed is never taken
// back.
static u32 tcp_win(Tcp *c) {
    u32 w = WINDOW_OF(c), all = w;
    if (air_full(c->app)) {
        w = c->edge - c->rcv;
        if ((i32)w < 0) {
            w = 0;
        }
        if (w > all) {
            w = all;
        }
        if (!c->held) {
            ++net_count.held;
        }
        c->held = 1;
    } else {
        c->edge = c->rcv + w;
        c->held = 0;
    }
    return w;
}

static void seg(Tcp *c, u8 flags, u32 seq, const u8 *d, u32 n) {
    u8 *p = frame_buffer + 54;
    u32 h = 20;
    memset(p, 0, 24);
    put16(p, c->lport);
    put16(p + 2, c->pport);
    put32(p + 4, seq);
    put32(p + 8, flags & 16 ? c->rcv : 0);
    p[13] = flags;
    put16(p + 14, tcp_win(c));
    if (flags & 2) {
        p[20] = 2;
        p[21] = 4;
        put16(p + 22, MSS);
        h = 24;
    }
    p[12] = (u8)(h << 2);
    if (n) {
        memcpy(p + h, d, n);
    }
    c->ack = 0;
    ip_send(c->mac, net.ip, c->ip, 6, 64, h + n, 16);
}

static void tcp_out(int t) {
    Tcp *c = &tcp[t];
    u32 sent, k;
    if (c->state != T_UP) {
        return;
    }
    while ((sent = c->nxt - c->una) < c->n && sent < c->wnd) {
        k = c->n - sent;
        if (k > c->mss) {
            k = c->mss;
        }
        if (k > c->wnd - sent) {
            k = c->wnd - sent;
        }
        if (!sent) {
            c->t = GetTickCount();
        }
        seg(c, 0x18, c->nxt, tcp_tx[t] + sent, k);
        c->nxt += k;
    }
}

static int tcp_write(int t, const u8 *d, u32 n) {
    Tcp *c = &tcp[t];
    if (c->state != T_UP || n > TCP_TX - c->n) {
        return 0;
    }
    memcpy(tcp_tx[t] + c->n, d, n);
    c->n += n;
    tcp_out(t);
    return 1;
}

static void tcp_reset(int t) {
    Tcp *c = &tcp[t];
    if (c->state != T_FREE) {
        seg(c, 0x14, c->nxt, NULL, 0);
    }
    c->state = T_FREE;
}

static int holes(int t) {
    u32 i;
    for (i = 0; i < LATER; ++i) {
        if (later[i].used && later[i].t == t) {
            return 1;
        }
    }
    return 0;
}

static void later_clear(int t) {
    u32 i;
    for (i = 0; i < LATER; ++i) {
        if (later[i].t == t) {
            later[i].used = 0;
        }
    }
}

static void later_keep(int t, u32 seq, const u8 *p, u32 n) {
    u32 i, spare = LATER;
    if (!n || n > FRAME || seq - tcp[t].rcv > TCP_WIN) {
        return;
    }
    for (i = 0; i < LATER; ++i) {
        if (!later[i].used) {
            spare = i;
        } else if (later[i].t == t && later[i].seq == seq && later[i].n >= n) {
            return;
        }
    }
    if (spare == LATER) {
        return;
    }
    later[spare].used = 1;
    later[spare].t = t;
    later[spare].seq = seq;
    later[spare].n = n;
    memcpy(later[spare].d, p, n);
    ++net_count.kept;
}

static void tcp_drop(int t) {
    int was = tcp[t].state;
    tcp[t].state = T_FREE;
    if (was == T_UP) {
        air_closed(t);
    }
}

static void tcp_in(const u8 *mac, const u8 *ip, const u8 *p, u32 all) {
    u32 off, n, f, seq, ack, i, k;
    int t, spare = -1;
    Tcp *c = NULL;
    const u8 *o;
    if (all < 20 || (off = (u32)(p[12] >> 4) * 4) < 20 || off > all) {
        return;
    }
    f = p[13];
    seq = be32(p + 4);
    ack = be32(p + 8);
    n = all - off;
    for (t = 0; t < TCPS; ++t) {
        if (tcp[t].state == T_FREE) {
            if (spare < 0) {
                spare = t;
            }
        } else if (tcp[t].lport == be16(p + 2) && tcp[t].pport == be16(p) && !memcmp(tcp[t].ip, ip, 16)) {
            c = &tcp[t];
            break;
        }
    }
    // the same port again: a new connection
    if ((f & 0x17) == 2 && c && c->state != T_SYN) {
        tcp_drop(t);
        spare = t;
        c = NULL;
    }
    if (!c) {
        Tcp r;
        int kind = (f & 0x17) == 2 ? air_port(be16(p + 2)) : 0;
        if (f & 4) {
            return;
        }
        if (!kind || spare < 0) {
            if (f & 2) {
                for (i = 0; i < 6 && net_count.no_port[i] && net_count.no_port[i] != be16(p + 2); ++i) {
                }
                if (i < 6) {
                    net_count.no_port[i] = (u16)be16(p + 2);
                }
                ++net_count.syn_no;
            }
            memset(&r, 0, sizeof r);
            memcpy(r.mac, mac, 6);
            memcpy(r.ip, ip, 16);
            r.lport = (u16)be16(p + 2);
            r.pport = (u16)be16(p);
            r.rcv = seq + n + (f & 3 ? 1 : 0);
            seg(&r, f & 16 ? 4 : 0x14, f & 16 ? ack : 0, NULL, 0);
            return;
        }
        c = &tcp[t = spare];
        memset(c, 0, sizeof *c);
        later_clear(t);
        memcpy(c->mac, mac, 6);
        memcpy(c->ip, ip, 16);
        c->lport = (u16)be16(p + 2);
        c->pport = (u16)be16(p);
        c->t_in = c->t_poke = GetTickCount();
        c->app = (u8)kind;
        c->state = T_SYN;
        c->rcv = seq + 1;
        c->mss = 1220;
        c->una = c->nxt = GetTickCount() * 64021u + (u32)t * 7919u;
        c->wnd = be16(p + 14);
        for (o = p + 20; o < p + off && *o; o += *o == 1 ? 1 : o[1]) {
            if (*o != 1) {
                if (o + 2 > p + off || o[1] < 2 || o + o[1] > p + off) {
                    break;
                }
                if (*o == 2 && o[1] == 4) {
                    c->mss = be16(o + 2);
                }
            }
        }
        if (c->mss < 200) {
            c->mss = 200;
        }
        if (c->mss > MSS) {
            c->mss = MSS;
        }
        c->t = GetTickCount();
        seg(c, 0x12, c->una, NULL, 0);
        return;
    }
    if (f & 4) {
        if (seq - c->rcv <= TCP_WIN) {
            tcp_drop(t);
        }
        return;
    }
    if (f & 2) {
        if (c->state == T_SYN) {
            seg(c, 0x12, c->una, NULL, 0);
        }
        return;
    }
    if (!(f & 16)) {
        return;
    }
    if (c->state == T_SYN) {
        if (ack != c->una + 1) {
            return;
        }
        c->una = c->nxt = ack;
        c->state = T_UP;
        c->tries = 0;
        air_open(t);
        if (c->state != T_UP) {
            return;
        }
    }
    c->wnd = be16(p + 14);
    k = ack - c->una;
    if (c->state == T_END) {
        if (ack == c->nxt) {
            c->state = T_FREE;
        }
        return;
    }
    if (k && k <= c->nxt - c->una) {
        memmove(tcp_tx[t], tcp_tx[t] + k, c->n - k);
        c->n -= k;
        c->una = ack;
        c->t = GetTickCount();
        c->tries = 0;
    }
    p += off;
    if (!n && !(f & 1) && (i32)(seq - c->rcv) < 0) {
        c->ack = 1; // a question whether we are still there
    }
    if (n || (f & 1)) {
        k = c->rcv - seq; // what we already have of this packet
                          // a hole, or all of it is old: say what we expect
        if (k > n) {
            if ((i32)k < 0) {
                ++net_count.gaps;
                c->hole = 1;
                later_keep(t, seq, p, n);
            }
            seg(c, 0x10, c->nxt, NULL, 0);
            return;
        }
        p += k;
        n -= k;
        c->rcv += n;
        c->ack = 1;
        if (n) {
            if (c->app == 3) {
                bad_compare(seq + k, p, n);
                if (c->pokes) {
                    waited(c, air_waits(t));
                }
            }
            c->t_in = GetTickCount();
            c->pokes = 0;
            c->opened = 0;
        }
        if (n && !air_data(t, p, n)) {
            if (c->state == T_UP) {
                tcp_reset(t);
                air_closed(t);
            }
            return;
        }
        if (c->state != T_UP) {
            return;
        }
        // the hole is closed: now what came too early
        for (i = 0; i < LATER; ++i) {
            if (!later[i].used || later[i].t != t || (i32)(later[i].seq - c->rcv) > 0) {
                continue;
            }
            later[i].used = 0;
            k = c->rcv - later[i].seq;
            if (k >= later[i].n) {
                continue;
            }
            n = later[i].n - k;
            c->rcv += n;
            if (!air_data(t, later[i].d + k, n)) {
                if (c->state == T_UP) {
                    tcp_reset(t);
                    air_closed(t);
                }
                return;
            }
            if (c->state != T_UP) {
                return;
            }
            // once more from the start. An end that came with older data is repeated by the iPhone
            f = 0;
            i = (u32)-1;
        }
        c->hole = (u8)holes(t);
        if (f & 1) {
            ++c->rcv;
            seg(c, 0x11, c->nxt, NULL, 0);
            ++c->nxt;
            c->state = T_END;
            c->t = GetTickCount();
            air_closed(t);
            return;
        }
    }
    tcp_out(t);
}

static void tcp_tick(void) {
    u32 now = GetTickCount();
    int t;
    for (t = 0; t < TCPS; ++t) {
        Tcp *c = &tcp[t];
        u32 wait = 300u << (c->tries > 4 ? 4 : c->tries);
        if (c->state == T_FREE) {
            continue;
        }
        // there is room again
        if (c->state == T_UP && c->held && !air_full(c->app)) {
            seg(c, 0x10, c->nxt, NULL, 0);
            c->opened = 1;
            c->t_poke = c->t_in = now;
        }
        if (c->state == T_UP && (c->hole || c->opened || air_waits(t)) && !air_full(c->app) &&
            now - c->t_in >= POKE_MS && now - c->t_poke >= (c->pokes < POKES ? POKE_MS : 250u)) {
            seg(c, 0x10, c->nxt, NULL, 0);
            c->t_poke = now;
            ++stalls.sent;
            // nothing is on its way: the iPhone has nothing to say
            if (++c->pokes >= POKES) {
                c->opened = 0;
                if (!holes(t)) {
                    c->hole = 0;
                }
            }
        }
        if (now - c->t < wait || (c->state == T_UP && !c->n)) {
            continue;
        }
        if (++c->tries > 8 || (c->state == T_END && c->tries > 3)) {
            if (c->state != T_END) {
                tcp_reset(t), air_closed(t);
            }
            c->state = T_FREE;
            continue;
        }
        c->t = now;
        ++net_count.resent;
        if (c->state == T_SYN) {
            seg(c, 0x12, c->una, NULL, 0);
        } else if (c->state == T_END) {
            seg(c, 0x11, c->nxt - 1, NULL, 0);
        }
        // a closed window is asked again with one byte
        else {
            c->nxt = c->una;
            if (c->wnd) {
                tcp_out(t);
            } else {
                seg(c, 0x18, c->una, tcp_tx[t], 1);
                c->nxt = c->una + 1;
            }
        }
    }
}

// ---- receiving ------------------------------------------------------------------------------------------------------
static void icmp_in(const u8 *mac, const u8 *h, const u8 *p, u32 n) {
    if (n < 8) {
        return;
    }
    switch (p[0]) {
    case 135:
        ++net_count.ns;
        if (n >= 24 && h[7] == 255 && !memcmp(p + 8, net.ip, 16)) {
            static const u8 M1[6] = {0x33, 0x33, 0, 0, 0, 1};
            int dad = !be32(h + 8) && !be32(h + 20);
            net_na(dad ? M1 : mac, dad ? ALL_NODES : h + 8, dad ? 0x20 : 0x60);
        }
        break;
    case 136:
        ++net_count.na;
        break;
    case 133:
        ++net_count.rs;
        break;
    case 134:
        ++net_count.ra;
        break;
    case 128:
        ++net_count.echo;
        if (n <= FRAME - 54 && h[24] != 0xFF) {
            memcpy(frame_buffer + 54, p, n);
            frame_buffer[54] = 129;
            ip_send(mac, net.ip, h + 8, 58, 64, n, 2);
        }
        break;
    case 130:
    case 131:
    case 132:
    case 143:
        ++net_count.mld;
        break;
    default:
        ++net_count.other;
    }
}

// The USB driver of the unit sometimes damages one byte, always the same one: the first after the last whole word of a
// block (19 of 19 in the run of 2026-12-28). The place is known, so the checksum tells the right value, and the iPhone
// need not send the packet again. r: what l4_sum gave. p: the content after the IPv6 header, at: where in the block it
// starts
static int tail_repair(u8 *p, u32 len, u32 at, u32 r) {
    u32 o = (block_length & ~3u) - at, v;
    if (!(block_length & 3) || at + len != block_length || o >= len) {
        return 0;
    }
    if (!(o & 1)) {
        r = (r & 0xFF) << 8 | r >> 8; // the upper half of a 16 bit number
    }
    // sums are counted modulo 65535
    v = p[o] + r;
    if (v >= 0xFFFF) {
        v -= 0xFFFF;
    }
    if (v > 0xFF) {
        return 0; // one byte cannot be the reason
    }
    p[o] = (u8)v;
    return 1;
}

static void eth_in(u8 *f, u32 n, int act) {
    const u8 *h = f + 14, *p;
    u32 len, next, r;
    ++net_count.frames;
    if (n < 14) {
        return;
    }
    if (be16(f + 12) != 0x86DD) {
        if (be16(f + 12) == 0x800 || be16(f + 12) == 0x806) {
            ++net_count.v4;
        } else {
            ++net_count.other;
        }
        return;
    }
    if (n < 54 || h[0] >> 4 != 6 || (len = be16(h + 4)) > n - 54) {
        ++net_count.other;
        return;
    }
    if (!(f[0] & 1) && memcmp(f, net.mac, 6)) {
        ++net_count.other;
        return;
    }
    if (h[24] != 0xFF && memcmp(h + 24, net.ip, 16)) {
        ++net_count.other;
        return;
    }
    // options before the real content
    for (p = h + 40, next = h[6]; next == 0 || next == 60;) {
        u32 k;
        if (len < 8 || (k = 8 + 8u * p[1]) > len) {
            return;
        }
        next = p[0];
        p += k;
        len -= k;
    }
    if (next != 6 && next != 17 && next != 58) {
        ++net_count.other;
        return;
    }
    if (next == 17) {
        if (len < 8 || be16(p + 4) < 8 || be16(p + 4) > len) {
            return;
        }
        len = be16(p + 4);
    }
    if ((r = l4_sum(h, next, p, len)) != 0) {
        ++net_count.badsum;
        if (tail_repair(f + (p - f), len, frame_offset + (u32)(p - f), r)) {
            ++net_count.repaired;
        } else {
            if (next == 6 && act) {
                bad_keep(p, len);
            }
            return;
        }
    }
    if (next == 6) {
        ++net_count.tcp;
    } else if (next == 17) {
        ++net_count.udp;
    }
    if (next == 58) {
        if (act) {
            icmp_in(f + 6, h, p, len);
        } else {
            ++net_count.other;
        }
        return;
    }
    if (!act || h[24] == 0xFF) {
        return;
    }
    if (next == 6) {
        tcp_in(f + 6, h + 8, p, len);
    } else {
        air_udp(be16(p + 2), p + 8, len - 8, f + 6, h + 8, be16(p));
    }
}

static void ntb_in_all(u8 *b, u32 n, int act) {
    u32 all, ndp, k, i, at, len, crc;
    if (!n) {
        return; // only marks the end of the block before
    }
    ++net_count.blocks;
    if (n < 28 || memcmp(b, "NCMH", 4) || le16(b + 4) != 12 || (all = le16(b + 8)) > n) {
        if (net_count.bad_blocks++ < 3) {
            rpt_s("unexpected USB network block, ");
            rpt_u(n);
            rpt_s(" bytes, starts ");
            rpt_b(b, n < 12 ? n : 12);
            rpt_nl();
        }
        return;
    }
    if (!all) {
        all = n;
    }
    for (k = 0, ndp = le16(b + 10); ndp && k < 16; ++k, ndp = le16(b + ndp + 6)) {
        if (ndp < 12 || ndp + 16 > all || memcmp(b + ndp, "NCM", 3) || (b[ndp + 3] != '0' && b[ndp + 3] != '1') ||
            ndp + (len = le16(b + ndp + 4)) > all) {
            ++net_count.bad_blocks;
            return;
        }
        crc = b[ndp + 3] == '1' ? 4 : 0;
        at = ndp + len;
        for (i = ndp + 8; i + 4 <= at; i += 4) {
            u32 o = le16(b + i), m = le16(b + i + 2);
            if (!o || !m) {
                break;
            }
            if (o + m > all || m <= crc) {
                ++net_count.bad_blocks;
                return;
            }
            block_length = all;
            frame_offset = o;
            eth_in(b + o, m - crc, act);
        }
    }
}

// One USB transfer. 1 = something came, 0 = nothing within the time, -1 = the iPhone has left
static int net_poll(u32 pipe, u32 wait, int act) {
    DWORD got = 0;
    int t;
    if (!io(CPL_READ, pipe, wait, block_input, CPL_BUF, &got)) {
        return GetLastError() == 1460 ? 0 : GetLastError() == 1167 ? -1 : (Sleep(5), 0);
    }
    if (!net_count.first && got) {
        net_count.first = GetTickCount();
    }
    ntb_in_all(block_input, got, act);
    // one confirmation for the whole block
    for (t = 0; t < TCPS; ++t) {
        if (tcp[t].ack && tcp[t].state == T_UP) {
            seg(&tcp[t], 0x10, tcp[t].nxt, NULL, 0);
        }
    }
    return 1;
}

static u32 pow2(u32 v, u32 lo) {
    return v < lo || v > 512 || (v & (v - 1)) ? lo : v;
}

static HANDLE net_start(void) {
    u32 i, any = 0;
    memset(&net_count, 0, sizeof net_count);
    memset(&stalls, 0, sizeof stalls);
    memset(&bad_packet, 0, sizeof bad_packet);
    memset(tcp, 0, sizeof tcp);
    memset(&net, 0, sizeof net);
    if (!(driver_status.pipes >> CPL_NCM_A & 1)) {
        rpt_s("the network pipe is not open");
        rpt_nl();
        return NULL;
    }
    for (i = 0; i < 6; ++i) {
        any |= net.mac[i] = driver_status.ncm[0].mac[i];
    }
    if (!any) {
        rpt_s("the iPhone gave no network address for us");
        rpt_nl();
        return NULL;
    }
    net.align = pow2(driver_status.ncm[0].out_align, 4);
    net.div = pow2(driver_status.ncm[0].out_divisor, 4);
    net.rem = driver_status.ncm[0].out_remainder % net.div;
    net.ip[0] = 0xFE;
    net.ip[1] = 0x80;
    memcpy(net.ip + 8, net.mac, 3);
    net.ip[8] ^= 2;
    net.ip[11] = 0xFF;
    net.ip[12] = 0xFE;
    memcpy(net.ip + 13, net.mac + 3, 3);
    InitializeCriticalSection(&net.cs);
    net.ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    return net.ev ? CreateThread(NULL, 65536, net_tx, NULL, 0x10000, NULL) : NULL;
}

static void net_end(HANDLE t) {
    if (!t) {
        return;
    }
    net.stop = 1;
    SetEvent(net.ev);
    WaitForSingleObject(t, 9000);
    CloseHandle(t);
}

// What the driver noted: the set-up of the network, and the iPhone's own notices about it (connected or not, speed).
// Called again and again.
static void net_notes(void) {
    static const char *step[CPL_SET_STEPS] = {"setting 0", "format", "block size", "setting 1", "filter", "listening"};
    static CplNotes k;
    static u32 told, session, ended;
    DWORD got = 0;
    u32 i;
    const u8 *d;
    if (!DeviceIoControl(driver, CPL_NOTES, NULL, 0, &k, sizeof k, &got, NULL) || got != sizeof k) {
        return;
    }
    if (session != k.session) {
        session = k.session;
        told = ended = 0;
        rpt_s("network set-up:");
        for (i = 0; i < CPL_SET_STEPS; ++i) {
            if (k.set[i] != CPL_SKIPPED) {
                rpt_s(i ? ", " : " ");
                rpt_s(step[i]);
                if (k.set[i]) {
                    rpt_s(" FAILED ");
                    rpt_u(k.set[i]);
                } else {
                    rpt_s(" ok");
                }
            }
        }
        rpt_s(", abilities ");
        rpt_x(k.abilities);
        rpt_nl();
    }
    for (; told < k.count && told < CPL_NOTE_LOG; ++told) {
        d = k.log[told].d;
        rpt_s("the iPhone reports, ");
        rpt_u(k.log[told].ms - k.ready_ms);
        rpt_s(" ms after the set-up: ");
        if (k.log[told].len >= 8 && d[0] == 0xA1 && d[1] == 0) {
            rpt_s(d[2] ? "network connected" : "network not connected");
        } else if (k.log[told].len >= 16 && d[0] == 0xA1 && d[1] == 0x2A) {
            rpt_s("speed ");
            rpt_u((d[8] | (u32)d[9] << 8 | (u32)d[10] << 16 | (u32)d[11] << 24) / 1000000);
            rpt_s(" Mbit/s");
        } else {
            rpt_s("notice ");
            rpt_u(d[1]);
            rpt_s(", ");
            rpt_u(k.log[told].len);
            rpt_s(" bytes");
        }
        rpt_nl();
    }
    if (k.end && !ended && driver_status.state == CPL_S_READY) {
        ended = 1;
        rpt_s("listening for notices ended, USB error ");
        rpt_u(k.end);
        rpt_nl();
    }
}

static void count(const char *s, u32 v) {
    if (v) {
        rpt_s(", ");
        rpt_s(s);
        rpt_s(" ");
        rpt_u(v);
    }
}

static void net_report(const char *name) {
    u32 i;
    rpt_s(name);
    rpt_s(": blocks ");
    rpt_u(net_count.blocks);
    rpt_s(", frames ");
    rpt_u(net_count.frames);
    count("TCP", net_count.tcp);
    count("UDP", net_count.udp);
    count("neighbour questions", net_count.ns);
    count("neighbour answers", net_count.na);
    count("router questions", net_count.rs);
    count("router answers", net_count.ra);
    count("multicast", net_count.mld);
    count("echo", net_count.echo);
    count("IPv4", net_count.v4);
    count("other", net_count.other);
    count("BAD BLOCKS", net_count.bad_blocks);
    count("BAD CHECKSUMS", net_count.badsum);
    count("repaired", net_count.repaired);
    count("gaps", net_count.gaps);
    count("kept for later", net_count.kept);
    count("times held back", net_count.held);
    count("sent again", net_count.resent);
    count("refused connections", net_count.syn_no);
    for (i = 0; i < 6 && net_count.no_port[i]; ++i) {
        rpt_s(i ? "/" : " to port ");
        rpt_u(net_count.no_port[i]);
    }
    rpt_nl();
    rpt_s("video stood still ");
    rpt_u(stalls.waits);
    rpt_s(" times, together ");
    rpt_u(stalls.sum);
    rpt_s(" ms, longest ");
    rpt_u(stalls.most);
    rpt_s("; reminders ");
    rpt_u(stalls.sent);
    rpt_s("; damaged video packets ");
    rpt_u(bad_packet.seen);
    rpt_s(", of these with the right content ");
    rpt_u(bad_packet.same);
    rpt_nl();
}
