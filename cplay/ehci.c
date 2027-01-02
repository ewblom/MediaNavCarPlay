// ehci.c: controls the USB chip of the unit (EHCI, high speed) without the unit's own USB software.
//
// That software stays loaded and keeps the chip most of the time. We only borrow it: remember three registers, stop the
// two lists of the chip, run a list of our own, and put the three back afterwards. The chip is never reset and the
// power of the sockets never changes. What gets plugged in or out meanwhile stays marked in the port (P_CHANGED is
// never cleared here), so the unit's software still notices it afterwards.
//
// - Registers are only read while the clock of the chip runs, and only the ones named here: others can stop the unit.
// - The head of a queue is only written while the list stands still, otherwise the chip overwrites it with its own
// copy.
// - All pipes are in one list, also the one for notices of the network: for the iPhone there is no difference.
//
// Copyright (c) 2026 ewblom. Licence: GPL-3.0, see the file LICENSE. Sources of others: THIRD_PARTY_NOTICES.md.

#define REGISTERS(phys) ((volatile u32 *)(0xA0000000u | (phys))) // past the cache
#define BLOCK_CLOCKS    REGISTERS(0x1402101Cu)
#define CLOCKS_ON       0x000E0000u
#define CHIP            REGISTERS(0x14020000u)
#define CPU_KIND        0x800Cu     // Au13xx
#define CHIP_KIND       0x01000010u // version 1.0, registers at 0x10

// numbers of the registers, from chip.r on
enum {
    R_COMMAND,
    R_STATUS,
    R_INTERRUPTS,
    R_LIST = 6,
    R_CONFIGURED = 16,
    R_PORT
};

#define C_RUN      1u
#define C_RESET    2u
#define C_PERIODIC 0x10u
#define C_LIST     0x20u
#define C_DOORBELL 0x40u
#define S_HALTED   0x1000u
#define S_PERIODIC 0x4000u
#define S_LIST     0x8000u

#define P_CONNECTED 1u
#define P_CHANGED   2u
#define P_ENABLED   4u
#define P_RESET     0x100u
#define P_OTHER     0x2000u // belongs to the chip for slow devices
#define P_MARKS     0x2Au   // writing a 1 clears these

#define T_ACTIVE  0x80u
#define T_HALTED  0x40u
#define T_ERRORS  0x38u // in the chip's memory, too much data, or no proper answer
#define T_TOGGLE  0x80000000u
#define T_LEFT(t) ((t) >> 16 & 0x7FFF)
#define PID_OUT   0u
#define PID_IN    1u
#define PID_SETUP 2u

enum {
    Q_CONTROL,
    Q_MUX_IN,
    Q_MUX_OUT,
    Q_NET_IN,
    Q_NET_OUT,
    Q_BELL,
    QUEUES
};

// the results that the program knows from cplay.dll
#define U_OK      0u
#define U_TIMEOUT 0x0Cu
#define U_FAILED  0x0Du
#define U_STALLED 0x11u

#define STEPS      4u // descriptors of a queue. One of them is always idle: there the chip waits
#define BUFFERS    2u // of 16 KB for each pipe
#define PAGE       4096u
#define CHIP_MEM   (2 * PAGE + 4 * BUFFERS * CPL_BUF)
#define MARK       0xA5
#define CONTROL_MS 1000u

typedef struct {
    volatile u32 *head, *step; // as the chip reads them
    u32 first, last;           // steps counted since the queue started: first..last-1 are with the chip
} Queue;

static struct {
    CRITICAL_SECTION lock;    // for the queues and the registers
    CRITICAL_SECTION control; // one request at a time
    volatile u32 *r;
    u8 *mem;
    DWORD physical;
    u32 ports, port, taken, stuck, disturbed;
    u32 old_command, old_interrupts, old_list;
    Queue q[QUEUES];
} chip;

static u32 age(u32 since) {
    return GetTickCount() - since;
}

static u32 physical(const volatile void *p) {
    return chip.physical + (u32)((const volatile u8 *)p - chip.mem);
}

static u8 *buffer(u32 queue, u32 n) {
    return chip.mem + 2 * PAGE + ((queue - Q_MUX_IN) * BUFFERS + n % BUFFERS) * CPL_BUF;
}

static int clocks_on(void) {
    return (*BLOCK_CLOCKS & CLOCKS_ON) == CLOCKS_ON;
}

static u32 port_state(u32 n) {
    return chip.r[R_PORT + n];
}

static int settled(u32 reg, u32 mask, u32 want, u32 ms) {
    u32 t0 = GetTickCount(), n;
    for (n = 0; (chip.r[reg] & mask) != want; ++n) {
        if (age(t0) > ms) {
            return 0;
        }
        if (n > 1000) {
            Sleep(1);
        }
    }
    return 1;
}

// ---- queues (chip.lock held) ----------------------------------------------------------------------------------------
// The unit's software may set a bit in the same register at the same moment and so undo ours: ask once more.
static int list_runs(u32 on) {
    u32 want = on ? C_LIST : 0, i;
    for (i = 0; i < 3; ++i) {
        chip.r[R_COMMAND] = (chip.r[R_COMMAND] & ~(C_LIST | C_DOORBELL)) | want;
        if (settled(R_STATUS, S_LIST, on ? S_LIST : 0, 20) && (chip.r[R_COMMAND] & C_LIST) == want) {
            return 1;
        }
    }
    chip.stuck = 1; // then nothing may be changed any more
    return 0;
}

static volatile u32 *step(const Queue *q, u32 n) {
    return q->step + n % STEPS * 16;
}

// only while the list stands still
static void rewind(Queue *q, u32 toggle) {
    u32 i;
    q->first = q->last = 0;
    q->step[2] = 0;
    q->head[3] = 0;
    q->head[4] = physical(q->step);
    q->head[5] = 1;
    q->head[6] = toggle;
    for (i = 7; i < 17; ++i) {
        q->head[i] = 0;
    }
}

static void queue_open(u32 n, u32 address, u32 endpoint, u32 packet) {
    Queue *q = &chip.q[n];
    if (!list_runs(0)) {
        return;
    }
    // high speed; requests bring their own data toggle; the first queue is the head of the list
    q->head[1] = address | (endpoint & 15) << 8 | 2u << 12 | (n == Q_CONTROL ? 3u << 14 : 0) | (packet & 0x7FF) << 16;
    q->head[2] = 1u << 30;
    rewind(q, 0);
    list_runs(1);
}

// takes back everything that still waits. An unanswered packet keeps its turn, unless both sides start again
static void queue_restart(Queue *q, int again) {
    if (list_runs(0)) {
        rewind(q, again ? 0 : q->head[6] & T_TOGGLE);
        list_runs(1);
    }
}

static void push(Queue *q, u32 pid, u32 toggle, u32 from, u32 len) {
    volatile u32 *s = step(q, q->last), *idle = step(q, q->last + 1);
    u32 k;
    idle[2] = 0;
    s[0] = s[1] = physical(idle); // also after less data than asked for
    s[3] = from;
    for (k = 1; k < 5; ++k) {
        s[3 + k] = (from & ~(PAGE - 1)) + k * PAGE;
    }
    __asm__ volatile("sync");
    s[2] = toggle | len << 16 | 3u << 10 | pid << 8 | T_ACTIVE; // from here on it belongs to the chip
    __asm__ volatile("sync");
    ++q->last;
}

static u32 result(u32 token) {
    return !(token & T_HALTED) ? U_OK : token & T_ERRORS ? U_FAILED : U_STALLED;
}

// ---- borrowing ------------------------------------------------------------------------------------------------------
static void give_back(void) {
    EnterCriticalSection(&chip.lock);
    if (chip.taken) {
        chip.r[R_COMMAND] &= ~(C_LIST | C_DOORBELL);
        settled(R_STATUS, S_LIST, 0, 50);
        chip.r[R_COMMAND] &= ~C_RUN;
        settled(R_STATUS, S_HALTED, S_HALTED, 20);
        chip.r[R_LIST] = chip.old_list;
        chip.r[R_COMMAND] = chip.old_command;
        settled(R_STATUS, S_HALTED, 0, 20);
        chip.r[R_INTERRUPTS] = chip.old_interrupts;
        chip.taken = 0;
    }
    LeaveCriticalSection(&chip.lock);
}

static int take(void) {
    u32 i, k, ok = 0;
    EnterCriticalSection(&chip.lock);
    settled(R_COMMAND, C_DOORBELL, 0, 5); // it waits for an answer of the chip: let it have that first
    chip.old_command = chip.r[R_COMMAND] & ~(C_DOORBELL | C_RESET);
    if (chip.stuck || !(chip.old_command & C_RUN) || !(chip.r[R_CONFIGURED] & 1)) {
        goto out; // the unit's software does not use it, or not yet
    }
    chip.old_interrupts = chip.r[R_INTERRUPTS];
    chip.r[R_INTERRUPTS] = 0; // first: from here on it hears nothing
    chip.r[R_COMMAND] = chip.old_command & ~(C_LIST | C_PERIODIC);
    if (settled(R_STATUS, S_LIST | S_PERIODIC, 0, 50)) {
        chip.r[R_COMMAND] = chip.old_command & ~(C_LIST | C_PERIODIC | C_RUN);
        ok = settled(R_STATUS, S_HALTED, S_HALTED, 20);
    }
    if (!ok) {
        chip.r[R_COMMAND] = chip.old_command;
        chip.r[R_INTERRUPTS] = chip.old_interrupts;
        goto out;
    }
    chip.old_list = chip.r[R_LIST]; // the chip moves it along while it runs
    chip.taken = 1;
    for (i = 0; i < PAGE / 4; ++i) {
        ((volatile u32 *)chip.mem)[i] = 0;
    }
    for (i = 0; i < QUEUES; ++i) {
        Queue *q = &chip.q[i];
        q->head = (volatile u32 *)(chip.mem + i * 512);
        q->step = q->head + 32;
        for (k = 0; k < STEPS; ++k) {
            q->step[k * 16] = q->step[k * 16 + 1] = 1;
        }
        q->head[0] = physical(chip.mem + (i + 1) % QUEUES * 512) | 2;
        q->head[1] = 2u << 12 | (i == Q_CONTROL ? 3u << 14 : 0) | 64u << 16;
        q->head[2] = 1u << 30;
        rewind(q, 0);
    }
    __asm__ volatile("sync");
    chip.r[R_LIST] = physical(chip.mem);
    chip.r[R_COMMAND] = 8u << 16 | C_RUN;
    ok = settled(R_STATUS, S_HALTED, 0, 20) && list_runs(1);
    if (!ok) {
        give_back();
    }
out:
    LeaveCriticalSection(&chip.lock);
    return (int)ok;
}

// 0 = the unit's software has started the chip anew, so it is no longer ours and nothing is put back
static int still_ours(void) {
    int ok;
    EnterCriticalSection(&chip.lock);
    ok = clocks_on() && (chip.r[R_CONFIGURED] & 1) && (chip.r[R_COMMAND] & C_RUN) &&
         chip.r[R_LIST] - chip.physical < PAGE;
    if (!ok) {
        chip.taken = 0;
    } else if (chip.r[R_INTERRUPTS]) {
        // it switches them on again a second after something was plugged in or out
        chip.old_interrupts = chip.r[R_INTERRUPTS];
        chip.r[R_INTERRUPTS] = 0;
        ++chip.disturbed;
    }
    LeaveCriticalSection(&chip.lock);
    return ok;
}

// The one address in the list of the unit's software, so the only device it works with. 0 = none, or more than one.
// Only looks: the list goes on.
static u32 only_address(void) {
    u32 at = chip.r[R_LIST] & ~31u, first = at, found = 0, i;
    for (i = 0; i < 64 && at && at < 0x20000000u; ++i) {
        const volatile u32 *head = REGISTERS(at);
        u32 a = head[1] & 0x7F, next = head[0];
        if (a && found && a != found) {
            return 0;
        }
        found = a ? a : found;
        if ((next & 7) != 2) {
            return 0; // no head of a queue
        }
        at = next & ~31u;
        if (at == first) {
            return found;
        }
    }
    return 0;
}

// ---- the device -----------------------------------------------------------------------------------------------------
static int device_there(void) {
    return (port_state(chip.port) & (P_CONNECTED | P_ENABLED)) == (P_CONNECTED | P_ENABLED);
}

// 1 = a fast device answers now at address 0
static int port_reset(void) {
    volatile u32 *p = &chip.r[R_PORT + chip.port];
    *p = (*p & ~(P_MARKS | P_ENABLED)) | P_RESET;
    Sleep(50);
    *p = *p & ~(P_MARKS | P_RESET);
    if (!settled(R_PORT + chip.port, P_RESET, 0, 10)) {
        return 0;
    }
    Sleep(12);
    return device_there();
}

// One request to the device. Returns a result as above
static u32 request_once(u32 type, u32 req, u32 value, u32 index, u32 len, u8 *buf, u32 shift) {
    u8 *setup = chip.mem + PAGE - 64, *data = chip.mem + PAGE + shift;
    Queue *q = &chip.q[Q_CONTROL];
    u32 in = type & 0x80, t0, token, e;
    setup[0] = (u8)type;
    setup[1] = (u8)req;
    setup[2] = (u8)value;
    setup[3] = (u8)(value >> 8);
    setup[4] = (u8)index;
    setup[5] = (u8)(index >> 8);
    setup[6] = (u8)len;
    setup[7] = (u8)(len >> 8);
    if (in) {
        memset(data, MARK, len);
    } else if (len) {
        memcpy(data, buf, len);
    }
    EnterCriticalSection(&chip.lock);
    if (!chip.taken || chip.stuck) {
        LeaveCriticalSection(&chip.lock);
        return U_FAILED;
    }
    push(q, PID_SETUP, 0, physical(setup), 8);
    if (len) {
        push(q, in ? PID_IN : PID_OUT, T_TOGGLE, physical(data), len);
    }
    push(q, in && len ? PID_OUT : PID_IN, T_TOGGLE, 0, 0);
    LeaveCriticalSection(&chip.lock);
    for (t0 = GetTickCount();;) {
        EnterCriticalSection(&chip.lock);
        while (q->first != q->last && !((token = step(q, q->first)[2]) & T_ACTIVE) && !(token & T_HALTED)) {
            ++q->first;
        }
        e = q->first == q->last ? U_OK : token & T_HALTED ? result(token) : U_TIMEOUT;
        if (e == U_TIMEOUT && chip.taken && device_there() && age(t0) < CONTROL_MS) {
            LeaveCriticalSection(&chip.lock);
            Sleep(1);
            continue;
        }
        if (e != U_OK && chip.taken) {
            queue_restart(q, 1);
        }
        LeaveCriticalSection(&chip.lock);
        break;
    }
    if (e == U_OK && in) {
        memcpy(buf, data, len);
    }
    return e;
}

// Now and then the chip does not write the first byte of the last, not completely filled word. Then the mark is still
// there, and a question that only reads is asked again, with the answer moved so that its last word is full.
static u32 request(u32 type, u32 req, u32 value, u32 index, u32 len, u8 *buf) {
    u32 i, e;
    EnterCriticalSection(&chip.control);
    for (i = 0; i < 3; ++i) {
        e = request_once(type, req, value, index, len, buf, i ? -len & 3 : 0);
        if (e != U_OK || (type & 0xE0) == 0xC0 || !(type & 0x80) || !(len & 3) || buf[len & ~3u] != MARK) {
            break;
        }
    }
    LeaveCriticalSection(&chip.control);
    return e;
}
