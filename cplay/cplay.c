// cplay.dll: gives a normal program the raw USB pipes of an iPhone in CarPlay mode (usbmux and NCM).
//
// Runs in the kernel. It joins the unit's own USB stack (Jungo USBware.dll) through the stack's internal functions,
// exactly as the factory class drivers do. The addresses fit ONE build of USBware.dll, so Init first compares the whole
// code section with that build and refuses everything else. It writes nothing to the registry or to storage. Removing
// it hands the iPhone back.
//
// Rules of the stack:
// - It has one global lock, not recursive. match/attach/detach/done are called with it held. Our own entry points
//   take it.
// - Synchronous requests AND usb_stop release the lock while they wait, so state can change across them.
// - Transfers complete on a thread of the stack: buffers must be kernel memory, never a program's pointer.
// - Program memory is only touched without the lock, so that a bad pointer cannot leave USB blocked.
//
// Copyright (c) 2026 ewblom. Licence: GPL-3.0, see the file LICENSE. Sources of others: THIRD_PARTY_NOTICES.md.

#include "cplay.h"
#include "usbware_id.h"

// ---- USBware.dll 3.5.14.82 ------------------------------------------------------------------------------------------
typedef struct Node Node;
typedef struct Dev Dev;
typedef struct Pipe Pipe;
typedef struct Drv Drv;

// only the beginning
struct Node {
    Drv *drv;
    u32 r4;
    Node *next; // of the same driver
};

struct Drv {
    const void *methods;
    u32 bus;
    const char *name;
    u32 rc;
    Drv *next, **prev;
    Node *nodes;
};

typedef struct {
    void *va;
    u32 phys;
    void *mbuf;
} Xbuf;

typedef struct Xfer {
    Pipe *pipe;
    void *priv;
    void *dma;
    Xbuf *buf;
    u32 len, actual;
    u16 flags, pad;
    u32 timeout, status;
} Xfer;

// 0x28 bytes
typedef struct {
    Dev *dev;
    u32 r4;
    const u8 *desc;
    u32 index, r10;
    void *eps;
    u32 r18;
    Pipe *pipes;
    u32 r20, r24;
} Iface;

typedef struct {
    u32 how;
    i32 config, iface;
    u32 vid, pid, rev;
    Dev *dev;
    Iface *ifc;
    u32 r20, r24, r28;
    i32 r2c;
} Ivars;

typedef struct {
    void *match, *attach, *detach, *suspend, *resume, *bus, *added, *removed, *end;
} Methods;

typedef void (*Done)(Xfer *, void *priv, u32 status);

#define FN(a, ret, ...) ((ret (*)(__VA_ARGS__))(a))
#define usb_register    FN(0xC09BF520, u32, u32 bus, const Methods *, const char *name, u32 priv, Drv **)
#define usb_unregister  FN(0xC09BEEE0, u32, Drv *)
#define usb_offer_again FN(0xC09BF808, u32, Node *) // takes a device from its driver and offers it to all of them
#define usb_lock        FN(0xC09BAA4C, u32, void)
#define usb_unlock      FN(0xC09BAA6C, u32, void)
#define usb_request     FN(0xC09C2FB0, u32, Dev *, const u8 *setup, void *buf)
#define usb_config      FN(0xC09D2B10, u32, Dev *, u32 index, u32 msg)
#define usb_alternate   FN(0xC09C3084, u32, Iface *, u32 alt)
#define usb_open        FN(0xC09C2498, u32, Iface *, u32 ep, u32 flags, Pipe **)
#define usb_stop        FN(0xC09C33B4, u32, Pipe *)
#define usb_close       FN(0xC09C178C, u32, Pipe *)
#define usb_sleep       FN(0xC09B6EF4, u32, u32 ms) // releases the lock meanwhile
#define usb_alloc       FN(0xC09C1CD0, Xfer *, Dev *)
#define usb_fill        FN(0xC09C1E7C, void, Xfer *, Pipe *, void *priv, Xbuf *, u32 len, u32 flags, u32 timeout, Done)
#define usb_submit      FN(0xC09C2648, u32, Xfer *)
#define usb_free        FN(0xC09C1DB0, void, Xfer *)
// handle of the global lock, 0 until the stack has started
#define STACK_LOCK         (*(volatile u32 *)0xC0AF4C4C)
#define STACK_FIRST        (*(Drv *volatile *)0xC0AF4C60) // the drivers
#define STACK_DRIVERS      (*(volatile u32 *)0xC0AF4C64)  // end of the driver list, same
#define dev_configs(d)     (((const u8 *)(d))[0x51])
#define dev_ifaces(d)      (*(Iface **)((u8 *)(d) + 0x3C))
#define dev_config_desc(d) (*(const u8 **)((u8 *)(d) + 0x54))
// method of the controller driver
#define pipe_reset_toggle(p) (*(void (**)(Pipe *))(*(u8 **)((u8 *)(p) + 0x30) + 0x10))(p)
#define node_ivars(n) (*(Ivars **)((u8 *)(n) + 0x24) ? *(Ivars **)((u8 *)(n) + 0x24) : *(Ivars **)((u8 *)(n) + 0x20))

#define U_OK          0
#define U_IN_PROGRESS 2
#define U_CANCELLED   0x13
#define U_STALLED     0x11
#define SHORT_OK      4
#define PRIORITY      0x11 // the factory iPod driver answers 0x10
// the stack gives up a write after this many ms. The network may be closed for long, and then only the newest packets
// matter
#define TX_LIMIT(pipe) ((pipe) == CPL_MUX ? 5000u : 1000u)
#define NETWORKS       1 // the second one stays in alternate setting 0, as in the projects that work
#define SWITCH_TRIES   3

// ---- state ----------------------------------------------------------------------------------------------------------
#define RX_SLOTS 2

enum {
    FREE,
    BUSY,
    FULL
};

typedef struct {
    Xfer *x;
    Xbuf b;
    u32 state, status, len;
} Slot;

typedef struct {
    Pipe *in, *out;
    Slot rx[RX_SLOTS], tx;
    u32 head, in_ep, out_ep;
    HANDLE rx_event, tx_event;
    i32 reading, writing; // one reader and one writer per pipe
} Chan;

static struct {
    Drv *drv;
    Node *node;
    Dev *dev;
    HMODULE usbware;
    u8 *mem;
    Chan ch[CPL_PIPES];
    // the interrupt pipe on which the iPhone reports the state of the network
    Pipe *bell;
    Slot note;
    CplNotes log;
    u32 full, closing, attaching, restarting, taking;
    i32 users;
    CplStatus st;
} sound;

static void wake(void) {
    u32 i;
    for (i = 0; i < CPL_PIPES; ++i) {
        SetEvent(sound.ch[i].rx_event);
        SetEvent(sound.ch[i].tx_event);
    }
}

// ---- transfers ------------------------------------------------------------------------------------------------------
static void rx_done(Xfer *x, void *priv, u32 status) {
    Slot *s = priv;
    Chan *c = &sound.ch[((u8 *)s - (u8 *)sound.ch) / sizeof(Chan)];
    s->status = status;
    s->len = x->actual;
    s->state = FULL;
    SetEvent(c->rx_event);
}

static void tx_done(Xfer *x, void *priv, u32 status) {
    Slot *s = priv;
    Chan *c = &sound.ch[((u8 *)s - (u8 *)sound.ch) / sizeof(Chan)];
    s->status = status;
    s->len = x->actual;
    s->state = FULL;
    SetEvent(c->tx_event);
}

static u32 submit(Pipe *p, Slot *s, u32 len, u32 flags, u32 timeout, Done done) {
    u32 e;
    s->state = BUSY;
    s->status = 0;
    s->len = 0;
    s->b.phys = 0;
    s->b.mbuf = NULL;
    usb_fill(s->x, p, s, &s->b, len, flags, timeout, done);
    e = usb_submit(s->x);
    if (e == U_IN_PROGRESS || e == U_OK) {
        return U_OK;
    }
    s->state = FREE;
    sound.st.last_error = e;
    return e;
}

// keeps both receive buffers waiting at the iPhone, in order
static u32 arm(Chan *c) {
    u32 i, e;
    for (i = 0; i < RX_SLOTS; ++i) {
        Slot *s = &c->rx[(c->head + i) % RX_SLOTS];
        if (s->state == FREE && (e = submit(c->in, s, CPL_BUF, SHORT_OK, 0, rx_done)) != U_OK) {
            return e;
        }
    }
    return U_OK;
}

// The iPhone may wait with the network until somebody fetches its notices, so one transfer always waits for the next
// notice.
static void bell_done(Xfer *x, void *priv, u32 status);

static void bell_arm(void) {
    u32 e = submit(sound.bell, &sound.note, 64, SHORT_OK, 0, bell_done);
    if (e != U_OK) {
        sound.log.end = e;
    }
}

// called by the stack, lock held. The transfer is out of all lists here, so it may start again
static void bell_done(Xfer *x, void *priv, u32 status) {
    u32 n = x->actual;
    sound.note.state = FREE;
    if (status != U_OK) {
        sound.log.end = status;
        return;
    }
    if (sound.log.count < CPL_NOTE_LOG) {
        sound.log.log[sound.log.count].ms = GetTickCount();
        sound.log.log[sound.log.count].len = n;
        memcpy(sound.log.log[sound.log.count].d, sound.note.b.va, n > 16 ? 16 : n);
    }
    ++sound.log.count;
    if (sound.bell && !sound.closing && sound.st.state != CPL_S_GONE) {
        bell_arm();
    }
}

// lock held
static void bell_close(void) {
    if (sound.bell) {
        usb_stop(sound.bell);
        usb_close(sound.bell);
    }
    sound.bell = NULL;
    if (sound.note.x) {
        usb_free(sound.note.x);
    }
    sound.note.x = NULL;
    sound.note.state = FREE;
}

// lock held
static u32 bell_open(Iface *f) {
    struct {
        const u8 *desc;
        u32 refs;
    } *ep = f->eps;

    u32 i, e;
    for (i = 0; i < f->desc[4]; ++i) {
        if (ep[i].desc && (ep[i].desc[3] & 3) == 3 && (ep[i].desc[2] & 0x80)) {
            if (!(sound.note.x = usb_alloc(sound.dev))) {
                return 7;
            }
            if ((e = usb_open(f, ep[i].desc[2], 1, &sound.bell)) != U_OK) {
                sound.bell = NULL;
                bell_close();
                return e;
            }
            bell_arm();
            return sound.log.end;
        }
    }
    return CPL_SKIPPED;
}

// lock held
static void chan_close(Chan *c) {
    u32 i;
    if (c->in) {
        usb_stop(c->in); // cancels: every waiting transfer reports back before this returns
    }
    if (c->out) {
        usb_stop(c->out);
    }
    if (c->in) {
        usb_close(c->in);
    }
    if (c->out) {
        usb_close(c->out);
    }
    c->in = c->out = NULL;
    for (i = 0; i <= RX_SLOTS; ++i) {
        Slot *s = i < RX_SLOTS ? &c->rx[i] : &c->tx;
        if (s->x) {
            usb_free(s->x);
        }
        s->x = NULL;
        s->state = FREE;
    }
}

// lock held
static u32 chan_open(u32 n, Iface *f) {
    Chan *c = &sound.ch[n];
    const u8 *d = f->desc;
    u32 i, e = U_OK, in = 0, out = 0;

    struct {
        const u8 *desc;
        u32 refs;
    } *ep = f->eps;

    for (i = 0; i < d[4]; ++i) {
        if (ep[i].desc && (ep[i].desc[3] & 3) == 2) {
            if (ep[i].desc[2] & 0x80) {
                in = ep[i].desc[2];
            } else {
                out = ep[i].desc[2];
            }
        }
    }
    if (!in || !out) {
        return 0xA;
    }
    c->head = 0;
    c->in_ep = in;
    c->out_ep = out;
    for (i = 0; i <= RX_SLOTS; ++i) {
        Slot *s = i < RX_SLOTS ? &c->rx[i] : &c->tx;
        s->state = FREE;
        if (!(s->x = usb_alloc(sound.dev))) {
            e = 7;
            goto fail;
        }
    }
    if ((e = usb_open(f, in, 1, &c->in)) != U_OK) {
        c->in = NULL;
        goto fail;
    }
    if ((e = usb_open(f, out, 1, &c->out)) != U_OK) {
        c->out = NULL;
        goto fail;
    }
    sound.st.pipes |= 1u << n;
    return U_OK;
fail:
    chan_close(c);
    return e;
}

// ---- the iPhone arrives and leaves (called by the stack, lock held) -------------------------------------------------
static u32 request(u32 type, u32 req, u32 value, u32 index, u32 len, void *buf) {
    u8 q[8];
    q[0] = (u8)type;
    q[1] = (u8)req;
    q[2] = (u8)value;
    q[3] = (u8)(value >> 8);
    q[4] = (u8)index;
    q[5] = (u8)(index >> 8);
    q[6] = (u8)len;
    q[7] = (u8)(len >> 8);
    return usb_request(sound.dev, q, buf);
}

// A stalled pipe stays blocked until both sides start again. Same steps as the stack's own 0xC09C2D0C, but waiting for
// the answer. Called by a program's thread with the lock held. usb_stop and request release the lock while they wait,
// and the iPhone may leave meanwhile. Then cp_detach waits until `restarting` is 0 again before it closes the pipes, so
// they stay valid in here.
static void unstall(Chan *c, Pipe *p, u32 ep) {
    u32 i, session = sound.st.session, e;
    ++sound.restarting;
    usb_stop(p);
    if (session != sound.st.session) {
        goto out; // the iPhone has left
    }
    if (p == c->in) {
        for (i = 0; i < RX_SLOTS; ++i) {
            if (c->rx[i].state == FULL && c->rx[i].status != U_OK) {
                c->rx[i].state = FREE;
            }
        }
    }
    pipe_reset_toggle(p);
    e = request(0x02, 1, 0, ep, 0, NULL); // CLEAR_FEATURE, ENDPOINT_HALT
    if (e != U_OK && session == sound.st.session) {
        sound.st.last_error = e;
    }
out:
    --sound.restarting;
}

static int is_class(const u8 *d, u32 a, u32 b, u32 c) {
    return d && d[5] == a && d[6] == b && d[7] == c;
}

static u32 le(const u8 *p, u32 n) {
    u32 v = 0;
    while (n--) {
        v = v << 8 | p[n];
    }
    return v;
}

// Two descriptors of a control interface: 0x0F names the string with the network address that the unit has to use, 0x1A
// holds the abilities.
static u32 ncm_byte(u32 control_if, u32 kind, u32 size, u32 at) {
    const u8 *p = dev_config_desc(sound.dev), *end;
    int here = 0;
    for (end = p + le(p + 2, 2); p + 2 <= end && p[0] >= 2 && p + p[0] <= end; p += p[0]) {
        if (p[1] == 4 && p[0] >= 9) {
            here = p[2] == control_if;
        } else if (here && p[1] == 0x24 && p[0] >= size && p[2] == kind) {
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

// Order as in Linux and in the BMW project, whose iPhone kept the network closed until it was done this way: address,
// alternate setting 0, block sizes, alternate setting 1, packet filter, and from then on somebody always listens on the
// interrupt pipe and the data pipe. Steps that an iPhone may refuse without harm only show up in the notes.
static u32 ncm_open(u32 n, Iface *control, Iface *data) {
    u8 t[28];
    u32 i, e, s, num = control->desc[2], *set = sound.log.set;
    sound.st.ncm[n].control_if = num;
    sound.st.ncm[n].has_interrupt = control->desc[4] != 0;
    if ((s = ncm_byte(num, 0x0F, 13, 3)) != 0) {
        u8 m[26];
        memset(m, 0, sizeof m);
        if (request(0x80, 6, 0x300 | s, 0x409, sizeof m, m) == U_OK && m[0] == 26 && m[1] == 3) {
            for (i = 0; i < 6; ++i) {
                sound.st.ncm[n].mac[i] = (u8)(hex(m[2 + 4 * i]) << 4 | (hex(m[4 + 4 * i]) & 15));
            }
        }
    }
    set[CPL_SET_IDLE] = usb_alternate(data, 0);
    memset(t, 0, sizeof t);
    if ((e = request(0xA1, 0x80, 0, num, sizeof t, t)) != U_OK) {
        return e; // GET_NTB_PARAMETERS
    }
    sound.log.formats = le(t + 2, 2);
    sound.st.ncm[n].in_max = le(t + 4, 4);
    sound.st.ncm[n].out_max = le(t + 16, 4);
    sound.st.ncm[n].out_divisor = le(t + 20, 2);
    sound.st.ncm[n].out_remainder = le(t + 22, 2);
    sound.st.ncm[n].out_align = le(t + 24, 2);
    // SET_NTB_FORMAT: 16 bit
    if (sound.log.formats & 2) {
        set[CPL_SET_FORMAT] = request(0x21, 0x84, 0, num, 0, NULL);
    }
    if (sound.st.ncm[n].in_max > CPL_BUF) {
        t[0] = (u8)CPL_BUF;
        t[1] = (u8)(CPL_BUF >> 8);
        t[2] = t[3] = 0;
        // SET_NTB_INPUT_SIZE: fits our buffers
        if ((e = set[CPL_SET_SIZE] = request(0x21, 0x86, 0, num, 4, t)) != U_OK) {
            return e;
        }
        sound.st.ncm[n].in_max = CPL_BUF;
    }
    if ((e = set[CPL_SET_ACTIVE] = usb_alternate(data, 1)) != U_OK) {
        return e;
    }
    sound.log.abilities = ncm_byte(num, 0x1A, 6, 5);
    // SET_ETHERNET_PACKET_FILTER: own, broadcast, multicast
    if (sound.log.abilities & 1) {
        set[CPL_SET_FILTER] = request(0x21, 0x43, 0x1E, num, 0, NULL);
    }
    if ((e = chan_open(CPL_NCM_A + n, data)) != U_OK) {
        return e;
    }
    set[CPL_SET_LISTEN] = bell_open(control);
    sound.log.ready_ms = GetTickCount();
    return arm(&sound.ch[CPL_NCM_A + n]);
}

#define E_INVALID 87
#define E_SMALL   122
#define E_IN_USE  170
#define E_GONE    1167
#define E_IO      1117
#define E_TIME    1460

static i32 cp_match(Node *node) {
    const Ivars *v = node_ivars(node);
    if (!v || sound.closing || sound.node || v->vid != 0x5AC || (v->pid & 0xFFF0) != 0x12A0 || v->config != -1 ||
        v->r2c != -1) {
        return 0;
    }
    // did not work: leave it to the factory
    if (sound.st.switches >= SWITCH_TRIES && dev_configs(v->dev) < 5) {
        sound.st.switches = 0;
        return 0;
    }
    return PRIORITY;
}

static u32 configure(void) {
    Iface *f;
    u32 i, n, e, ncm = 0;
    sound.st.config_index = sound.st.configs - 1;
    if ((e = usb_config(sound.dev, sound.st.config_index, 1)) != U_OK) {
        return e;
    }
    f = dev_ifaces(sound.dev);
    n = dev_config_desc(sound.dev)[4];
    for (i = 0; i < n; ++i) {
        if (is_class(f[i].desc, 0xFF, 0xFE, 2) && !sound.ch[CPL_MUX].in) {
            if ((e = chan_open(CPL_MUX, &f[i])) != U_OK) {
                return e;
            }
        } else if (is_class(f[i].desc, 2, 0x0D, 0) && i + 1 < n && ncm < NETWORKS &&
                   is_class(f[i + 1].desc, 0x0A, 0, 1)) {
            // visible in pipes; usbmux still works
            if ((e = ncm_open(ncm, &f[i], &f[i + 1])) != U_OK) {
                sound.st.last_error = e;
            }
            ++ncm;
        }
    }
    return sound.st.pipes & 1 ? U_OK : 0xA;
}

static u32 cp_attach(Node *node) {
    u32 i, e;
    u8 reply = 0xFF, *p = (u8 *)&sound.st.last_error;
    if (sound.node || sound.closing) {
        return 0xA;
    }
    sound.attaching = 1;
    i = sound.st.switches;
    memset(p, 0, sizeof sound.st - (u32)(p - (u8 *)&sound.st));
    sound.st.switches = i;
    memset(&sound.log, 0, sizeof sound.log);
    sound.log.size = sizeof sound.log;
    for (i = 0; i < CPL_SET_STEPS; ++i) {
        sound.log.set[i] = CPL_SKIPPED;
    }
    sound.node = node;
    sound.dev = node_ivars(node)->dev;
    sound.log.session = ++sound.st.session;
    sound.st.configs = dev_configs(sound.dev);
    // normal mode: ask for the mode with NCM. The iPhone then reconnects by itself
    if (sound.st.configs < 5) {
        sound.st.state = CPL_S_SWITCHING;
        ++sound.st.switches;
        e = request(0xC0, 0x52, 0, 4, 1, &reply);
        if (e != U_OK || reply != 0) {
            sound.st.state = CPL_S_REFUSED;
            sound.st.last_error = e;
        }
    } else {
        sound.st.switches = 0;
        e = configure();
        if (e != U_OK) {
            bell_close();
            for (i = 0; i < CPL_PIPES; ++i) {
                chan_close(&sound.ch[i]);
            }
            sound.st.pipes = 0;
            sound.st.last_error = e;
            sound.st.state = CPL_S_CONFIG_FAILED;
        } else {
            sound.st.state = CPL_S_READY;
        }
    }
    sound.attaching = 0;
    return U_OK; // keep the iPhone even after an error, so that it can be read in the status
}

static u32 cp_detach(Node *node) {
    u32 i;
    if (node != sound.node) {
        return U_OK;
    }
    sound.st.state = CPL_S_GONE;
    ++sound.st.session;
    sound.st.pipes = 0;
    while (sound.restarting) {
        usb_sleep(5); // see unstall
    }
    bell_close();
    for (i = 0; i < CPL_PIPES; ++i) {
        chan_close(&sound.ch[i]);
    }
    sound.node = NULL;
    sound.dev = NULL;
    wake();
    return U_OK;
}

static const Methods DRIVER_METHODS = {cp_match, cp_attach, cp_detach, NULL, NULL, NULL, NULL, NULL, NULL};

// An iPhone that was there before us belongs to the factory's iPod driver, and the stack offers it to us only after the
// next plug-in. So take it over. Only until the first iPhone: one that we gave up stays with the factory. Lock held.
static void take_over(void) {
    Drv *d;
    Node *n;
    if (sound.st.state != CPL_S_WAITING || sound.taking) {
        return;
    }
    for (d = STACK_FIRST; d; d = d->next) {
        for (n = d->bus == 1 ? d->nodes : NULL; n; n = n->next) {
            if (cp_match(n)) {
                sound.taking = 1; // the lock is free now and then meanwhile
                usb_offer_again(n);
                sound.taking = 0;
                return;
            }
        }
    }
}

// The same for our own iPhone, when a program could not get any further with it
static DWORD again(void) {
    DWORD e = E_GONE;
    usb_lock();
    if (sound.node && !sound.attaching && !sound.taking && !sound.closing) {
        sound.taking = 1;
        usb_offer_again(sound.node);
        sound.taking = 0;
        e = 0;
    }
    usb_unlock();
    return e;
}

// ---- programs -------------------------------------------------------------------------------------------------------
static BOOL fail(DWORD e) {
    SetLastError(e);
    return FALSE;
}

static int live(const CplIo *q) {
    return sound.st.state == CPL_S_READY && q->session == sound.st.session && (sound.st.pipes >> q->pipe & 1) &&
           !sound.closing;
}

static DWORD do_read(Chan *c, const CplIo *q, u8 *out, DWORD *got) {
    DWORD t0 = GetTickCount(), wait = q->wait_ms > CPL_WAIT_MAX ? CPL_WAIT_MAX : q->wait_ms, used;
    Slot *s;
    u32 e;
    for (;;) {
        usb_lock();
        if (!live(q)) {
            usb_unlock();
            return E_GONE;
        }
        e = arm(c);
        s = &c->rx[c->head];
        if (s->state == FULL) {
            break; // leaves with the lock
        }
        usb_unlock();
        if (e != U_OK) {
            return E_IO;
        }
        used = GetTickCount() - t0;
        if (used >= wait) {
            return E_TIME; // the transfer stays with the iPhone, nothing gets lost
        }
        WaitForSingleObject(c->rx_event, wait - used);
    }
    e = s->status;
    used = s->len;
    if (e != U_OK) {
        s->state = FREE;
        c->head = (c->head + 1) % RX_SLOTS;
        sound.st.last_error = e;
        if (e == U_STALLED) {
            unstall(c, c->in, c->in_ep);
        }
        usb_unlock();
        return e == U_CANCELLED ? E_GONE : E_IO;
    }
    usb_unlock();
    if (used > CPL_BUF) {
        return E_IO;
    }
    // safe without the lock: a FULL slot is ours, and its memory lives until Deinit
    memcpy(out, s->b.va, used);
    *got = used;
    usb_lock();
    if (live(q) && s->state == FULL) {
        s->state = FREE;
        c->head = (c->head + 1) % RX_SLOTS;
        sound.st.rx_bytes[q->pipe] += used;
        arm(c);
    }
    usb_unlock();
    return 0;
}

static DWORD do_write(Chan *c, const CplIo *q, const u8 *data, u32 len, DWORD *got) {
    DWORD t0 = GetTickCount(), limit = TX_LIMIT(q->pipe);
    Slot *s = &c->tx;
    u32 e;
    usb_lock();
    e = !live(q) ? E_GONE : s->state == BUSY ? E_IN_USE : 0;
    usb_unlock();
    if (e) {
        return e;
    }
    memcpy(s->b.va, data, len);
    usb_lock();
    if (!live(q)) {
        usb_unlock();
        return E_GONE;
    }
    e = submit(c->out, s, len, 0, limit, tx_done);
    usb_unlock();
    if (e != U_OK) {
        return E_IO;
    }
    for (;;) {
        usb_lock();
        if (!live(q)) {
            usb_unlock();
            return E_GONE;
        }
        if (s->state != BUSY) {
            break;
        }
        usb_unlock();
        if (GetTickCount() - t0 > limit + 2000) {
            return E_TIME;
        }
        WaitForSingleObject(c->tx_event, 500);
    }
    e = s->status;
    *got = s->len;
    s->state = FREE;
    if (e == U_OK) {
        sound.st.tx_bytes[q->pipe] += s->len;
    } else {
        sound.st.last_error = e;
    }
    if (e == U_STALLED) {
        unstall(c, c->out, c->out_ep);
    }
    usb_unlock();
    return e == U_OK ? 0 : E_IO;
}

BOOL CPL_IOControl(DWORD ctx, DWORD code, u8 *in, DWORD inlen, u8 *out, DWORD outlen, DWORD *ret) {
    CplIo q;
    CplStatus st;
    DWORD e, got = 0;
    Chan *c;
    i32 *turn;
    if (ret) {
        *ret = 0;
    }
    if (code == CPL_STATUS) {
        if (!out || outlen < sizeof st) {
            return fail(E_SMALL);
        }
        if (sound.full) {
            usb_lock();
            take_over();
        }
        memcpy(&st, &sound.st, sizeof st);
        if (sound.full) {
            usb_unlock();
        }
        memcpy(out, &st, sizeof st);
        if (ret) {
            *ret = sizeof st;
        }
        return TRUE;
    }
    if (code == CPL_NOTES) {
        CplNotes k;
        if (!out || outlen < sizeof k) {
            return fail(E_SMALL);
        }
        if (sound.full) {
            usb_lock();
        }
        memcpy(&k, &sound.log, sizeof k);
        if (sound.full) {
            usb_unlock();
        }
        memcpy(out, &k, sizeof k);
        if (ret) {
            *ret = sizeof k;
        }
        return TRUE;
    }
    if (code == CPL_AGAIN && sound.full) {
        InterlockedIncrement(&sound.users);
        e = again();
        InterlockedDecrement(&sound.users);
        return e ? fail(e) : TRUE;
    }
    if (!sound.full || !in || inlen != sizeof q || (code != CPL_READ && code != CPL_WRITE)) {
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
    c = &sound.ch[q.pipe];
    turn = code == CPL_READ ? &c->reading : &c->writing;
    InterlockedIncrement(&sound.users);
    if (sound.closing) {
        e = E_GONE;
    } else if (InterlockedExchange(turn, 1)) {
        e = E_IN_USE;
    } else {
        e = code == CPL_READ ? do_read(c, &q, out, &got) : do_write(c, &q, out, outlen, &got);
        InterlockedExchange(turn, 0);
    }
    InterlockedDecrement(&sound.users);
    if (ret) {
        *ret = got;
    }
    return e ? fail(e) : TRUE;
}

// ---- start and end --------------------------------------------------------------------------------------------------
static u32 fingerprint(void) {
    const volatile u32 *p = (const volatile u32 *)USBWARE_TEXT;
    u32 n = USBWARE_SIZE / 4, h = 0x811C9DC5u;
    while (n--) {
        h = (h ^ *p++) * 0x01000193u;
    }
    return h;
}

static void drop(void) {
    u32 i;
    for (i = 0; i < CPL_PIPES; ++i) {
        if (sound.ch[i].rx_event) {
            CloseHandle(sound.ch[i].rx_event);
        }
        if (sound.ch[i].tx_event) {
            CloseHandle(sound.ch[i].tx_event);
        }
    }
    if (sound.mem) {
        VirtualFree(sound.mem, 0, MEM_RELEASE);
    }
    if (sound.usbware) {
        FreeLibrary(sound.usbware);
    }
    memset(&sound, 0, sizeof sound);
}

DWORD CPL_Init(DWORD context, const void *bus) {
    u32 i, k, e;
    u8 *m;
    DWORD info = context;
    if (sound.st.size || (info != CPL_CHECK_ONLY && info != CPL_FULL)) {
        return 0;
    }
    // already loaded: only makes sure that it stays
    if (!(sound.usbware = LoadLibraryW(L"USBware.dll"))) {
        return 0;
    }
    // another version, or not started
    if (fingerprint() != USBWARE_HASH || !STACK_LOCK || !STACK_DRIVERS) {
        drop();
        SetLastError(1150);
        return 0;
    }
    sound.st.size = sizeof sound.st;
    sound.st.version = CPL_VERSION;
    sound.st.state = CPL_S_CHECKED;
    if (info == CPL_CHECK_ONLY) {
        return 1;
    }
    m = sound.mem = VirtualAlloc(NULL, CPL_PIPES * (RX_SLOTS + 1) * CPL_BUF + 4096, MEM_COMMIT, PAGE_READWRITE);
    if (!m) {
        drop();
        return 0;
    }
    for (i = 0; i < CPL_PIPES; ++i) {
        Chan *c = &sound.ch[i];
        for (k = 0; k < RX_SLOTS; ++k, m += CPL_BUF) {
            c->rx[k].b.va = m;
        }
        c->tx.b.va = m;
        m += CPL_BUF;
        c->rx_event = CreateEventW(NULL, FALSE, FALSE, NULL);
        c->tx_event = CreateEventW(NULL, FALSE, FALSE, NULL);
        if (!c->rx_event || !c->tx_event) {
            drop();
            return 0;
        }
    }
    sound.note.b.va = m;
    sound.st.state = CPL_S_WAITING;
    sound.full = 1;
    usb_lock();
    e = usb_register(1, &DRIVER_METHODS, "cplay", 0, &sound.drv);
    usb_unlock();
    if (e != U_OK || !sound.drv) {
        drop();
        return 0;
    }
    return 1;
}

BOOL CPL_Deinit(DWORD ctx) {
    if (sound.full) {
        sound.closing = 1;
        usb_lock();
        while (sound.attaching || sound.taking) {
            usb_unlock();
            Sleep(10);
            usb_lock();
        }
        // detaches: stops all transfers, then offers the iPhone to the factory drivers
        usb_unregister(sound.drv);
        usb_unlock();
        while (sound.users > 0) {
            wake();
            Sleep(10);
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
    return TRUE;
}
