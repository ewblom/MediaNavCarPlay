// cplay.dll: gives a normal program the raw USB pipes of an iPhone in CarPlay mode (usbmux and NCM), see cplay.h.
//
// It controls the USB chip itself (ehci.c) and needs no address inside the unit's own USB software, so it does not
// depend on the version of that.
//
// - A socket without anything in it: we borrow the chip and wait for the iPhone.
// - Something else is plugged in: the chip goes back at once, and the unit's software finds it as newly plugged in.
// - Something was there first: it is asked at its own address what it is. Only an iPhone is taken over.
//
// Rules: `turn` is held for everything that changes the connection, chip.lock only for a moment. Program memory is only
// touched without a lock.
//
// Copyright (c) 2026 ewblom. Licence: GPL-3.0, see the file LICENSE. Sources of others: THIRD_PARTY_NOTICES.md.

#include "cplay.h"
#include "usbware_id.h"
#include "ehci.c"
#define REPORT_SIZE CPL_TEXT_MAX
#include "report.h"

#define E_INVALID 87
#define E_SMALL   122
#define E_IN_USE  170
#define E_VERSION 1150
#define E_GONE    1167
#define E_IO      1117
#define E_TIME    1460

#define TICK_MS      20u
#define START_MS     10000u // when the car starts, the unit's own software may need a moment
#define QUIET_MS     2000u  // the unit's software is done with what was plugged in or out
#define STEADY_MS    100u
#define SWITCH_TRIES 3
#define CHANGES      40u // of the sockets in the notes
#define SILENT_TRIES 3
#define TX_LIMIT(p)  ((p) == CPL_MUX ? 5000u : 1000u)
#define SPIN_US      150u // most packets are gone by then, and Sleep takes much longer
#define OUR_ADDRESS  1u

static struct {
    CRITICAL_SECTION turn;
    HANDLE thread;
    HINSTANCE dll;
    u32 full, closing, phone;
    u32 was, since, judged; // the sockets while the unit's software has the chip
    u32 changes;            // of the sockets, in the notes
    u32 refused, silent;    // so many times in a row the device did not answer
    i32 users, reading[CPL_PIPES], writing[CPL_PIPES];
    u32 in_ep[CPL_PIPES], out_ep[CPL_PIPES], bell_size;
    u32 slow_writes, read_errors, write_errors;
    LARGE second;
    u8 config[1024];
    char given[CPL_TEXT_MAX]; // the notes on their way to the program
    CplStatus st;
    CplNotes log;
} usb;

// ---- what happened, for the report of the program -------------------------------------------------------------------
static void note(const char *s) {
    rpt_u(GetTickCount());
    rpt_c(' ');
    rpt_s(s);
}

static void note_x(const char *s, u32 v) {
    rpt_s(s);
    rpt_x(v);
}

static void note_u(const char *s, u32 v) {
    rpt_s(s);
    rpt_u(v);
}

static void note_ports(void) {
    u32 i;
    for (i = 0; i < chip.ports; ++i) {
        note_x(" socket ", port_state(i));
    }
    rpt_nl();
}

// Gives the notes away, so that there is room for new ones
static DWORD take_notes(char *to) {
    DWORD n;
    EnterCriticalSection(&usb.turn);
    n = report_length;
    memcpy(usb.given, report_text, n);
    report_length = usb.changes = 0;
    LeaveCriticalSection(&usb.turn);
    memcpy(to, usb.given, n);
    return n;
}

// ---- descriptors ----------------------------------------------------------------------------------------------------
static u32 le(const u8 *p, u32 n) {
    u32 v = 0;
    while (n--) {
        v = v << 8 | p[n];
    }
    return v;
}

// the next descriptor of the configuration, NULL at the end
static const u8 *after(const u8 *p) {
    const u8 *end = usb.config + le(usb.config + 2, 2);
    p = p ? p + p[0] : usb.config;
    return p + 2 <= end && p[0] >= 2 && p + p[0] <= end ? p : NULL;
}

static const u8 *setting(u32 number, u32 alternate) {
    const u8 *p;
    for (p = after(NULL); p; p = after(p)) {
        if (p[1] == 4 && p[0] >= 9 && p[2] == number && p[3] == alternate) {
            return p;
        }
    }
    return NULL;
}

// kind 2 = bulk, 3 = interrupt; in = 0x80 or 0
static const u8 *endpoint(const u8 *p, u32 kind, u32 in) {
    while (p && (p = after(p)) && p[1] != 4) {
        if (p[1] == 5 && p[0] >= 7 && (p[3] & 3) == kind && (p[2] & 0x80) == in) {
            return p;
        }
    }
    return NULL;
}

// Two descriptors of a control interface: 0x0F names the string with the network address that the unit has to use, 0x1A
// holds the abilities.
static u32 ncm_byte(const u8 *p, u32 kind, u32 size, u32 at) {
    while ((p = after(p)) && p[1] != 4) {
        if (p[1] == 0x24 && p[0] >= size && p[2] == kind) {
            return p[at];
        }
    }
    return 0;
}

static u32 hex(u32 c) {
    return c >= '0' && c <= '9'   ? c - '0'
           : c >= 'A' && c <= 'F' ? c - 'A' + 10
           : c >= 'a' && c <= 'f' ? c - 'a' + 10
                                  : 16;
}

// ---- pipes ----------------------------------------------------------------------------------------------------------
static u32 in_queue(u32 pipe) {
    return pipe == CPL_MUX ? Q_MUX_IN : Q_NET_IN;
}

// chip.lock held. Keeps all buffers waiting at the iPhone, in order
static void arm(u32 queue, u32 buffers) {
    Queue *q = &chip.q[queue];
    while (chip.taken && !chip.stuck && q->last - q->first < buffers) {
        if (queue == Q_BELL) {
            push(q, PID_IN, 0, physical(chip.mem + PAGE - 128), usb.bell_size); // one packet: a full one has no end
        } else {
            push(q, PID_IN, 0, physical(buffer(queue, q->last)), CPL_BUF);
        }
    }
}

static u32 pipe_open(u32 pipe, const u8 *of) {
    const u8 *in = endpoint(of, 2, 0x80), *out = endpoint(of, 2, 0);
    u32 q = in_queue(pipe);
    if (!in || !out) {
        return 0xA;
    }
    EnterCriticalSection(&chip.lock);
    usb.in_ep[pipe] = in[2];
    usb.out_ep[pipe] = out[2];
    queue_open(q, OUR_ADDRESS, in[2], le(in + 4, 2));
    queue_open(q + 1, OUR_ADDRESS, out[2], le(out + 4, 2));
    usb.st.pipes |= 1u << pipe;
    LeaveCriticalSection(&chip.lock);
    return chip.stuck ? U_FAILED : U_OK;
}

// Order as in Linux and in the BMW project, whose iPhone kept the network closed until it was done this way: address,
// alternate setting 0, block sizes, alternate setting 1, packet filter, and from then on somebody always listens on the
// interrupt pipe and the data pipe. Steps that an iPhone may refuse without harm only show up in the notes.
static u32 network_open(const u8 *control, u32 data) {
    u8 t[28], m[26];
    u32 i, e, s, num = control[2], *set = usb.log.set;
    const u8 *bell = endpoint(control, 3, 0x80);
    usb.st.ncm[0].control_if = num;
    usb.st.ncm[0].has_interrupt = bell != NULL;
    if ((s = ncm_byte(control, 0x0F, 13, 3)) != 0) {
        if (request(0x80, 6, 0x300 | s, 0x409, sizeof m, m) == U_OK && m[0] == 26 && m[1] == 3) {
            for (i = 0; i < 6; ++i) {
                usb.st.ncm[0].mac[i] = (u8)(hex(m[2 + 4 * i]) << 4 | (hex(m[4 + 4 * i]) & 15));
            }
        }
    }
    set[CPL_SET_IDLE] = request(0x01, 11, 0, data, 0, NULL);
    if ((e = request(0xA1, 0x80, 0, num, sizeof t, t)) != U_OK) {
        return e; // GET_NTB_PARAMETERS
    }
    usb.log.formats = le(t + 2, 2);
    usb.st.ncm[0].in_max = le(t + 4, 4);
    usb.st.ncm[0].out_max = le(t + 16, 4);
    usb.st.ncm[0].out_divisor = le(t + 20, 2);
    usb.st.ncm[0].out_remainder = le(t + 22, 2);
    usb.st.ncm[0].out_align = le(t + 24, 2);
    // SET_NTB_FORMAT: 16 bit
    if (usb.log.formats & 2) {
        set[CPL_SET_FORMAT] = request(0x21, 0x84, 0, num, 0, NULL);
    }
    if (usb.st.ncm[0].in_max > CPL_BUF) {
        t[0] = (u8)CPL_BUF;
        t[1] = (u8)(CPL_BUF >> 8);
        t[2] = t[3] = 0;
        // SET_NTB_INPUT_SIZE: fits our buffers
        if ((e = set[CPL_SET_SIZE] = request(0x21, 0x86, 0, num, 4, t)) != U_OK) {
            return e;
        }
        usb.st.ncm[0].in_max = CPL_BUF;
    }
    if ((e = set[CPL_SET_ACTIVE] = request(0x01, 11, 1, data, 0, NULL)) != U_OK) {
        return e;
    }
    usb.log.abilities = ncm_byte(control, 0x1A, 6, 5);
    // SET_ETHERNET_PACKET_FILTER: own, broadcast, multicast
    if (usb.log.abilities & 1) {
        set[CPL_SET_FILTER] = request(0x21, 0x43, 0x1E, num, 0, NULL);
    }
    if ((e = pipe_open(CPL_NCM_A, setting(data, 1))) != U_OK) {
        return e;
    }
    EnterCriticalSection(&chip.lock);
    arm(Q_NET_IN, BUFFERS);
    if (bell) {
        usb.bell_size = le(bell + 4, 2) & 0x7FF;
        usb.bell_size = usb.bell_size > 64 ? 64 : usb.bell_size;
        queue_open(Q_BELL, OUR_ADDRESS, bell[2], le(bell + 4, 2));
        arm(Q_BELL, 1);
        set[CPL_SET_LISTEN] = U_OK;
    }
    LeaveCriticalSection(&chip.lock);
    usb.log.ready_ms = GetTickCount();
    return U_OK;
}

// The iPhone may wait with the network until somebody fetches its notices. `turn` held
static void listen(void) {
    Queue *q = &chip.q[Q_BELL];
    u32 token, n;
    EnterCriticalSection(&chip.lock);
    if (q->first != q->last && !((token = step(q, q->first)[2]) & T_ACTIVE)) {
        ++q->first;
        if (token & T_HALTED) {
            usb.log.end = result(token);
        } else {
            n = usb.bell_size - T_LEFT(token);
            if (usb.log.count < CPL_NOTE_LOG) {
                usb.log.log[usb.log.count].ms = GetTickCount();
                usb.log.log[usb.log.count].len = n;
                memcpy(usb.log.log[usb.log.count].d, chip.mem + PAGE - 128, n > 16 ? 16 : n);
            }
            ++usb.log.count;
            arm(Q_BELL, 1);
        }
    }
    LeaveCriticalSection(&chip.lock);
}

// ---- the iPhone arrives and leaves (`turn` held) --------------------------------------------------------------------
static u32 configure(void) {
    const u8 *p, *d;
    u32 e, all, mux = 0, ncm = 0;
    usb.st.config_index = usb.st.configs - 1;
    memset(usb.config, 0, sizeof usb.config);
    if ((e = request(0x80, 6, 0x200 | usb.st.config_index, 0, 9, usb.config)) != U_OK) {
        return e;
    }
    all = le(usb.config + 2, 2);
    if (all < 9 || all > sizeof usb.config) {
        return 0xA;
    }
    if ((e = request(0x80, 6, 0x200 | usb.st.config_index, 0, all, usb.config)) != U_OK) {
        return e;
    }
    if (le(usb.config + 2, 2) != all) {
        return 0xA;
    }
    if ((e = request(0, 9, usb.config[5], 0, 0, NULL)) != U_OK) {
        return e;
    }
    for (p = after(NULL); p; p = after(p)) {
        if (p[1] != 4 || p[0] < 9 || p[3]) {
            continue;
        }
        if (p[5] == 0xFF && p[6] == 0xFE && p[7] == 2 && !mux) {
            if ((e = pipe_open(CPL_MUX, p)) != U_OK) {
                return e;
            }
            mux = 1;
        } else if (p[5] == 2 && p[6] == 0x0D && !p[7] && !ncm && (d = setting(p[2] + 1u, 1)) && d[5] == 0x0A &&
                   d[7] == 1) {
            // visible in pipes; usbmux still works
            if ((e = network_open(p, d[2])) != U_OK) {
                usb.st.last_error = e;
            }
            ncm = 1;
        }
    }
    return mux ? U_OK : 0xA;
}

static void leave(void) {
    u32 i;
    EnterCriticalSection(&chip.lock);
    usb.phone = 0;
    usb.st.state = CPL_S_GONE;
    ++usb.st.session;
    usb.st.pipes = 0;
    if (chip.taken && list_runs(0)) {
        for (i = 0; i < QUEUES; ++i) {
            rewind(&chip.q[i], 0);
        }
        list_runs(1);
    }
    LeaveCriticalSection(&chip.lock);
    note("the iPhone is gone:");
    note_u(" bytes ", usb.st.rx_bytes[CPL_MUX] + usb.st.rx_bytes[CPL_NCM_A]);
    note_u(", slow writes ", usb.slow_writes);
    note_u(", errors reading ", usb.read_errors);
    note_u(" writing ", usb.write_errors);
    note_u(", interrupts switched on by others ", chip.disturbed);
    rpt_nl();
}

static int is_iphone(const u8 *d) {
    return le(d + 8, 2) == 0x5AC && (le(d + 10, 2) & 0xFFF0) == 0x12A0;
}

// It did not answer, or it was just pulled out: the next look at the socket finds it again. 0 = that did not help
// either
static int once_more(void) {
    if (++usb.silent < SILENT_TRIES) {
        return 1;
    }
    usb.silent = 0;
    return 0;
}

// Sets the iPhone at OUR_ADDRESS up. 0 = it did not want the CarPlay mode three times: leave it to the factory
static int begin(u32 configs) {
    u8 reply = 0xFF, *p = (u8 *)&usb.st.last_error;
    u32 i, e, switches = usb.st.switches;
    if (configs < 5 && switches >= SWITCH_TRIES) {
        usb.st.switches = 0;
        return 0;
    }
    EnterCriticalSection(&chip.lock);
    memset(p, 0, sizeof usb.st - (u32)(p - (u8 *)&usb.st));
    memset(&usb.log, 0, sizeof usb.log);
    usb.log.size = sizeof usb.log;
    for (i = 0; i < CPL_SET_STEPS; ++i) {
        usb.log.set[i] = CPL_SKIPPED;
    }
    usb.slow_writes = usb.read_errors = usb.write_errors = 0;
    usb.log.session = ++usb.st.session;
    usb.st.configs = configs;
    usb.st.state = CPL_S_SWITCHING;
    usb.phone = 1;
    LeaveCriticalSection(&chip.lock);
    // normal mode: ask for the mode with NCM. The iPhone then reconnects by itself
    if (configs < 5) {
        usb.st.switches = switches + 1;
        e = request(0xC0, 0x52, 0, 4, 1, &reply);
        if (e != U_OK || (reply != 0 && reply != MARK)) {
            usb.st.last_error = e;
            usb.st.state = CPL_S_REFUSED;
        }
        note_u("asked for CarPlay mode, result ", e);
        note_u(", answer ", reply);
        rpt_nl();
        return 1;
    }
    e = configure();
    if (e != U_OK) {
        usb.st.last_error = e;
        usb.st.pipes = 0;
    }
    usb.st.state = e == U_OK ? CPL_S_READY : CPL_S_CONFIG_FAILED;
    note_u("set up, result ", e);
    note_u(", network ", usb.st.last_error);
    note_u(", pipes ", usb.st.pipes);
    rpt_nl();
    return 1; // keep the iPhone even after an error, so that it can be read in the status
}

// The device in chip.port gets a new start. 0 = it is not for us
static int arrive(void) {
    u8 d[18];
    u32 e;
    memset(d, 0, sizeof d);
    EnterCriticalSection(&chip.lock);
    queue_open(Q_CONTROL, 0, 0, 64);
    LeaveCriticalSection(&chip.lock);
    if (!port_reset()) {
        note("no fast device:");
        note_ports();
        return once_more();
    }
    e = request(0x80, 6, 0x100, 0, sizeof d, d);
    note("device ");
    rpt_x(le(d + 8, 4));
    note_u(", configurations ", d[17]);
    note_u(", result ", e);
    rpt_nl();
    if (e == U_OK && !is_iphone(d)) {
        usb.silent = usb.st.switches = 0;
        return 0;
    }
    if (e != U_OK || request(0, 5, OUR_ADDRESS, 0, 0, NULL) != U_OK) {
        return once_more();
    }
    usb.silent = 0;
    Sleep(10);
    EnterCriticalSection(&chip.lock);
    queue_open(Q_CONTROL, OUR_ADDRESS, 0, 64);
    LeaveCriticalSection(&chip.lock);
    return begin(d[17]);
}

static void release(const char *why) {
    give_back();
    usb.judged = 1;
    usb.was = ~0u;
    note(why);
    note_x(": chip given back, command ", chip.r[R_COMMAND]);
    note_x(" status ", chip.r[R_STATUS]);
    note_ports();
}

static int borrow(void) {
    int ok = take();
    if (!ok && ++usb.refused > 3) {
        return 0; // tried again every two seconds: room for other notes
    }
    note(ok ? "chip borrowed:" : "chip NOT borrowed:");
    note_x(" command ", chip.old_command);
    note_x(" interrupts ", chip.old_interrupts);
    note_x(" list ", chip.old_list);
    note_ports();
    return ok;
}

// ---- watching -------------------------------------------------------------------------------------------------------
// A socket of the chip for slow devices does not count, and borrowing the fast chip does not touch it. On the unit of
// 2017 the first socket always belongs to that chip.
static int plugged(u32 i) {
    return (port_state(i) & (P_CONNECTED | P_OTHER)) == P_CONNECTED;
}

// The unit's software has the chip
static void watch_theirs(void) {
    u32 i, e, now = 0, used = 0, address;
    u8 d[18];
    if (chip.stuck) {
        return;
    }
    for (i = 0; i < chip.ports; ++i) {
        u32 s = port_state(i);
        now |= (s & (P_CONNECTED | P_OTHER | P_ENABLED | P_CHANGED)) << 16 * (i & 1);
        if (plugged(i)) {
            ++used;
            chip.port = i;
        }
    }
    if (now != usb.was) {
        // what was judged stays so until the socket is empty
        usb.judged = usb.judged && used;
        usb.was = now;
        usb.since = GetTickCount();
        if (usb.changes < CHANGES) {
            ++usb.changes;
            note("the unit has the chip:");
            note_ports();
        }
        return;
    }
    if (usb.judged || age(usb.since) < QUIET_MS) {
        return;
    }
    usb.since = GetTickCount(); // the next try, if this one leads to nothing
    if (!used) {
        borrow();
        return;
    }
    if (used > 1 || !device_there() || !(address = only_address())) {
        return;
    }
    if (!borrow()) {
        return;
    }
    memset(d, 0, sizeof d);
    EnterCriticalSection(&chip.lock);
    queue_open(Q_CONTROL, address, 0, 64);
    LeaveCriticalSection(&chip.lock);
    e = request(0x80, 6, 0x100, 0, sizeof d, d);
    if (e != U_OK || !is_iphone(d)) {
        release("something else was plugged in first");
        usb.judged = e == U_OK;
        return;
    }
    note("the iPhone was there first");
    rpt_nl();
    if (!arrive()) {
        release("the iPhone does not want to");
    }
}

static void watch_ours(void) {
    u32 i, t0;
    if (!still_ours()) {
        if (usb.phone) {
            leave();
        }
        usb.was = ~0u;
        note("the unit's software has started the chip anew");
        rpt_nl();
        return;
    }
    if (chip.stuck) {
        if (usb.phone) {
            leave();
        }
        release("THE CHIP DOES NOT STOP");
        return;
    }
    if (usb.phone) {
        if (device_there()) {
            listen();
        } else {
            leave();
        }
        return;
    }
    for (i = 0; i < chip.ports; ++i) {
        if (!plugged(i)) {
            continue;
        }
        usb.silent = chip.port == i ? usb.silent : 0;
        chip.port = i;
        for (t0 = GetTickCount(); age(t0) < STEADY_MS; Sleep(10)) {
            if (!plugged(i)) {
                return;
            }
        }
        if (!arrive()) {
            release("not for us");
        }
        return;
    }
}

static DWORD watch(void *x) {
    while (!usb.closing) {
        EnterCriticalSection(&usb.turn);
        if (chip.taken) {
            watch_ours();
        } else if (clocks_on()) {
            watch_theirs();
        }
        LeaveCriticalSection(&usb.turn);
        Sleep(TICK_MS);
    }
    return 0;
}

// The same iPhone once more. Its socket is only reset when setting it up had failed: a reset can end the CarPlay mode
static DWORD again(void) {
    DWORD e = E_GONE;
    u32 configs = usb.st.configs, failed_before = usb.st.state == CPL_S_CONFIG_FAILED;
    EnterCriticalSection(&usb.turn);
    if (usb.phone && chip.taken && !usb.closing && device_there()) {
        leave();
        if (!(failed_before ? arrive() : begin(configs))) {
            release("the iPhone does not want to");
        }
        e = 0;
    }
    LeaveCriticalSection(&usb.turn);
    return e;
}

// ---- programs -------------------------------------------------------------------------------------------------------
static BOOL fail(DWORD e) {
    SetLastError(e);
    return FALSE;
}

static int live(const CplIo *q) {
    return usb.st.state == CPL_S_READY && q->session == usb.st.session && (usb.st.pipes >> q->pipe & 1) &&
           !usb.closing && chip.taken && !chip.stuck;
}

// A blocked pipe stays blocked until both sides start again. chip.lock held, and released here: the request waits
static u32 failed(const CplIo *q, Queue *pipe, u32 token, u32 ep) {
    u32 e = token & T_ACTIVE ? U_TIMEOUT : result(token);
    usb.st.last_error = e;
    queue_restart(pipe, e == U_STALLED);
    LeaveCriticalSection(&chip.lock);
    if (e == U_STALLED && (e = request(0x02, 1, 0, ep, 0, NULL)) != U_OK && live(q)) { // CLEAR_FEATURE, ENDPOINT_HALT
        usb.st.last_error = e;
    }
    return E_IO;
}

static u32 micros(const LARGE *from) {
    LARGE now;
    u32 second = usb.second.lo;
    QueryPerformanceCounter(&now);
    now.lo -= from->lo;
    return second >= 1000000 ? now.lo / (second / 1000000) : now.lo * (1000000 / (second ? second : 1));
}

static DWORD do_read(const CplIo *q, u8 *out, DWORD *got) {
    u32 t0 = GetTickCount(), wait = q->wait_ms > CPL_WAIT_MAX ? CPL_WAIT_MAX : q->wait_ms, queue = in_queue(q->pipe);
    u32 token, n;
    Queue *c = &chip.q[queue];
    for (;;) {
        EnterCriticalSection(&chip.lock);
        if (!live(q)) {
            LeaveCriticalSection(&chip.lock);
            return E_GONE;
        }
        arm(queue, BUFFERS);
        token = step(c, c->first)[2];
        if (!(token & T_ACTIVE)) {
            break; // leaves with the lock
        }
        LeaveCriticalSection(&chip.lock);
        if (age(t0) >= wait) {
            return E_TIME; // the buffer stays with the iPhone, nothing gets lost
        }
        Sleep(1);
    }
    if (token & T_HALTED) {
        ++usb.read_errors;
        return failed(q, c, token, usb.in_ep[q->pipe]);
    }
    LeaveCriticalSection(&chip.lock);
    n = CPL_BUF - T_LEFT(token);
    if (n > CPL_BUF) {
        return E_IO;
    }
    // safe without the lock: this buffer does not go to the chip again before the next lines, and lives until Deinit
    memcpy(out, buffer(queue, c->first), n);
    EnterCriticalSection(&chip.lock);
    if (!live(q)) {
        LeaveCriticalSection(&chip.lock);
        return E_GONE;
    }
    ++c->first;
    usb.st.rx_bytes[q->pipe] += n;
    arm(queue, BUFFERS);
    LeaveCriticalSection(&chip.lock);
    *got = n;
    return 0;
}

static DWORD do_write(const CplIo *q, const u8 *data, u32 len, DWORD *got) {
    u32 t0 = GetTickCount(), queue = in_queue(q->pipe) + 1, token;
    Queue *c = &chip.q[queue];
    LARGE before;
    memcpy(buffer(queue, 0), data, len);
    EnterCriticalSection(&chip.lock);
    if (!live(q)) {
        LeaveCriticalSection(&chip.lock);
        return E_GONE;
    }
    push(c, PID_OUT, 0, physical(buffer(queue, 0)), len);
    QueryPerformanceCounter(&before);
    for (;;) {
        token = step(c, c->first)[2];
        if (!(token & T_ACTIVE)) {
            break; // leaves with the lock
        }
        LeaveCriticalSection(&chip.lock);
        if (micros(&before) >= SPIN_US) {
            ++usb.slow_writes;
            Sleep(1);
        }
        EnterCriticalSection(&chip.lock);
        if (!live(q)) {
            LeaveCriticalSection(&chip.lock);
            return E_GONE;
        }
        if (age(t0) > TX_LIMIT(q->pipe)) {
            token = step(c, c->first)[2];
            break;
        }
    }
    if (token & (T_ACTIVE | T_HALTED)) {
        ++usb.write_errors;
        return failed(q, c, token, usb.out_ep[q->pipe]);
    }
    ++c->first;
    *got = len - T_LEFT(token);
    usb.st.tx_bytes[q->pipe] += *got;
    LeaveCriticalSection(&chip.lock);
    return 0;
}

BOOL CPL_IOControl(DWORD ctx, DWORD code, u8 *in, DWORD inlen, u8 *out, DWORD outlen, DWORD *ret) {
    CplIo q;
    CplStatus st;
    CplNotes k;
    DWORD e, got = 0;
    i32 *turn;
    if (ret) {
        *ret = 0;
    }
    if (code == CPL_STATUS || code == CPL_NOTES) {
        u32 n = code == CPL_STATUS ? sizeof st : sizeof k;
        if (!out || outlen < n) {
            return fail(E_SMALL);
        }
        EnterCriticalSection(&chip.lock);
        memcpy(&st, &usb.st, sizeof st);
        memcpy(&k, &usb.log, sizeof k);
        LeaveCriticalSection(&chip.lock);
        memcpy(out, code == CPL_STATUS ? (void *)&st : (void *)&k, n);
        if (ret) {
            *ret = n;
        }
        return TRUE;
    }
    if (code == CPL_TEXT && usb.full) {
        if (!out || outlen < CPL_TEXT_MAX || !ret) {
            return fail(E_SMALL);
        }
        InterlockedIncrement(&usb.users);
        *ret = take_notes((char *)out);
        InterlockedDecrement(&usb.users);
        return TRUE;
    }
    if (code == CPL_AGAIN && usb.full) {
        InterlockedIncrement(&usb.users);
        e = again();
        InterlockedDecrement(&usb.users);
        return e ? fail(e) : TRUE;
    }
    if (!usb.full || !in || inlen != sizeof q || (code != CPL_READ && code != CPL_WRITE)) {
        return fail(E_INVALID);
    }
    memcpy(&q, in, sizeof q);
    if (q.pipe >= CPL_PIPES || (!out && outlen)) {
        return fail(E_INVALID);
    }
    if (code == CPL_READ && (!out || outlen < CPL_BUF)) {
        return fail(E_SMALL);
    }
    if (code == CPL_WRITE && outlen > CPL_BUF) {
        return fail(E_INVALID);
    }
    turn = code == CPL_READ ? &usb.reading[q.pipe] : &usb.writing[q.pipe];
    InterlockedIncrement(&usb.users);
    if (usb.closing) {
        e = E_GONE;
    } else if (InterlockedExchange(turn, 1)) {
        e = E_IN_USE;
    } else {
        e = code == CPL_READ ? do_read(&q, out, &got) : do_write(&q, out, outlen, &got);
        InterlockedExchange(turn, 0);
    }
    InterlockedDecrement(&usb.users);
    if (ret) {
        *ret = got;
    }
    return e ? fail(e) : TRUE;
}

// ---- start and end --------------------------------------------------------------------------------------------------
static void drop(void) {
    HINSTANCE dll = usb.dll;
    if (chip.mem && !chip.stuck) {
        FreePhysMem(chip.mem); // a chip that does not stop may still write there
    }
    memset(&chip, 0, sizeof chip);
    memset(&usb, 0, sizeof usb);
    usb.dll = dll;
    report_length = 0;
}

// The unit's software has started the chip
static int chip_runs(void) {
    u32 cpu;
    __asm__ volatile("mfc0 %0, $15" : "=r"(cpu));
    // on another processor, or without the clock, even a look at the chip can stop the unit
    if (cpu >> 16 != CPU_KIND || !clocks_on() || (CHIP[0] & 0xFFFF00FF) != CHIP_KIND) {
        return 0;
    }
    chip.r = CHIP + CHIP_KIND % 256 / 4;
    chip.ports = CHIP[1] & 15;
    return chip.ports && (chip.r[R_CONFIGURED] & 1);
}

// The driver does not need this version, but the owner should know that nobody tried another one yet. Where the code is
// somewhere else, this look can fail: Windows then refuses the driver, which means the same.
static int tried_version(void) {
    HINSTANCE usbware = LoadLibraryW(L"USBware.dll"); // already loaded: only makes sure that it stays
    int ok = usbware && fingerprint() == USBWARE_HASH;
    if (usbware) {
        FreeLibrary(usbware);
    }
    return ok;
}

DWORD CPL_Init(DWORD context, const void *bus) {
    u32 i;
    if (usb.st.size || (context != CPL_CHECK_ONLY && context != CPL_TRIED && context != CPL_FULL)) {
        return 0;
    }
    for (i = 0; i < START_MS / 100 && !chip_runs(); ++i) {
        Sleep(100);
    }
    if (!chip_runs() || (context == CPL_TRIED && !tried_version())) {
        drop();
        SetLastError(E_VERSION);
        return 0;
    }
    usb.st.size = sizeof usb.st;
    usb.st.version = CPL_VERSION;
    usb.st.state = CPL_S_CHECKED;
    if (context != CPL_FULL) {
        return 1;
    }
    chip.mem = AllocPhysMem(CHIP_MEM, PAGE_READWRITE | PAGE_NOCACHE, PAGE - 1, 0, &chip.physical);
    if (!chip.mem) {
        drop();
        return 0;
    }
    // the chip does not see what only is in the cache of the processor
    *(volatile u32 *)chip.mem = CHIP_KIND;
    if (*REGISTERS(chip.physical) != CHIP_KIND) {
        drop();
        return 0;
    }
    QueryPerformanceFrequency(&usb.second);
    InitializeCriticalSection(&chip.lock);
    InitializeCriticalSection(&chip.control);
    InitializeCriticalSection(&usb.turn);
    usb.st.state = CPL_S_WAITING;
    usb.was = ~0u;
    usb.full = 1;
    note_x("memory ", chip.physical);
    note_x(" kind ", CHIP[0]);
    note_x(" command ", chip.r[R_COMMAND]);
    note_x(" status ", chip.r[R_STATUS]);
    note_ports();
    usb.thread = CreateThread(NULL, 0, watch, NULL, 0, NULL);
    if (!usb.thread) {
        drop();
        return 0;
    }
    CeSetThreadPriority(usb.thread, 200);
    return 1;
}

BOOL CPL_Deinit(DWORD ctx) {
    if (usb.full) {
        usb.closing = 1;
        WaitForSingleObject(usb.thread, 0xFFFFFFFFu);
        CloseHandle(usb.thread);
        while (usb.users > 0) {
            Sleep(10);
        }
        if (chip.taken) {
            if (usb.phone) {
                leave();
            }
            release("the driver stops");
        }
    }
    drop();
    return TRUE;
}

DWORD CPL_Open(DWORD ctx, DWORD access, DWORD share) {
    return ctx;
}

BOOL CPL_Close(DWORD ctx) {
    return TRUE;
}

DWORD CPL_Read(DWORD ctx, void *b, DWORD n) {
    return (DWORD)-1;
}

DWORD CPL_Write(DWORD ctx, const void *b, DWORD n) {
    return (DWORD)-1;
}

DWORD CPL_Seek(DWORD ctx, i32 d, DWORD how) {
    return (DWORD)-1;
}

void CPL_PowerUp(DWORD ctx) {
}

void CPL_PowerDown(DWORD ctx) {
}

BOOL DllEntry(HINSTANCE inst, DWORD reason, void *reserved) {
    if (reason == 1) {
        usb.dll = inst;
    }
    return TRUE;
}
