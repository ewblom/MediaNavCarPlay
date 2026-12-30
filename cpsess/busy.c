// Which programs use the processor while CarPlay runs, and the navigation lets CarPlay go first.
//
// Part of cplive.c, inside live.c. The processor time of every thread is read after the first picture and at the end,
// the difference goes to the report. toolhelp.dll is loaded only here: without it the list is missing, and nothing
// else.
//
// Copyright (c) 2026 ewblom. Licence: GPL-3.0, see the file LICENSE. Sources of others: THIRD_PARTY_NOTICES.md.


#define BUSY_THREADS 600u
#define BUSY_SHOWN   8u

typedef struct {
    u32 size, usage, id, heap, module, threads, parent;
    i32 base;
    u32 flags;
    WCHAR name[260];
    u32 memory, key;
} ProcessEntry;

typedef struct {
    u32 size, usage, id, owner;
    i32 base, delta;
    u32 flags, key, current;
} ThreadEntry;

typedef struct {
    u32 id, owner, ms;
} Busy;

static struct {
    Busy first[BUSY_THREADS];
    u32 n, t_first, idle;
    HANDLE (*snap)(DWORD, DWORD);
    BOOL (*close)(HANDLE);
    BOOL (*process)(HANDLE, ProcessEntry *);
    BOOL (*process_next)(HANDLE, ProcessEntry *);
    BOOL (*thread)(HANDLE, ThreadEntry *);
    BOOL (*thread_next)(HANDLE, ThreadEntry *);
} busy_state;

#define ASIDE_THREADS 64u
#define ASIDE_LAST    255 /* the lowest priority: works only when nobody else wants to */

// The threads of the navigation that work after everything else for now. The handles stay open: a number could belong
// to another thread by then
static struct {
    HANDLE t[ASIDE_THREADS];
    i32 was[ASIDE_THREADS];
    u32 n, on, times, most, failed;
} aside_state;

static u32 busy_take(Busy *to) {
    ThreadEntry e;
    HANDLE h, t;
    u32 n = 0;
    int more;
    if (!busy_state.thread_next || (h = busy_state.snap(4, 0)) == INVALID_HANDLE_VALUE) {
        return 0;
    }
    e.size = sizeof e;
    for (more = busy_state.thread(h, &e); more && n < BUSY_THREADS; more = busy_state.thread_next(h, &e)) {
        if ((t = OpenThread(0, FALSE, e.id))) {
            to[n].id = e.id;
            to[n].owner = e.owner;
            to[n++].ms = thread_ms(t);
            CloseHandle(t);
        }
    }
    busy_state.close(h);
    return n;
}

static void busy_start(void) {
    HMODULE m = LoadLibraryW(L"toolhelp.dll");
    memset(&busy_state, 0, sizeof busy_state);
    if (m) {
        busy_state.snap = GetProcAddressW(m, L"CreateToolhelp32Snapshot");
        busy_state.close = GetProcAddressW(m, L"CloseToolhelp32Snapshot");
        busy_state.process = GetProcAddressW(m, L"Process32First");
        busy_state.process_next = GetProcAddressW(m, L"Process32Next");
        busy_state.thread = GetProcAddressW(m, L"Thread32First");
        busy_state.thread_next = GetProcAddressW(m, L"Thread32Next");
    }
    if (!busy_state.snap || !busy_state.close || !busy_state.process || !busy_state.process_next ||
        !busy_state.thread) {
        busy_state.thread_next = NULL;
    }
    busy_state.n = busy_take(busy_state.first);
    busy_state.idle = GetIdleTime();
    busy_state.t_first = GetTickCount();
}

static void busy_report(void) {
    static Busy last[BUSY_THREADS];
    ProcessEntry e;
    HANDLE h;
    u32 n, i, j, k, most;
    int more;
    if (!busy_state.t_first) {
        return;
    }
    rpt_s("the processor had nothing to do for ");
    rpt_u(GetIdleTime() - busy_state.idle);
    rpt_s(" of ");
    rpt_u(GetTickCount() - busy_state.t_first);
    rpt_s(" ms; it worked for");
    n = busy_take(last);
    for (i = 0; i < n; ++i) {
        for (j = 0; j < busy_state.n && busy_state.first[j].id != last[i].id; ++j) {
        }
        last[i].ms -= j < busy_state.n ? busy_state.first[j].ms : 0;
    }
    // everything of one program goes to its first thread
    for (i = 0; i < n; ++i) {
        for (j = i + 1; j < n; ++j) {
            if (last[j].owner == last[i].owner) {
                last[i].ms += last[j].ms;
                last[j].ms = 0;
            }
        }
    }
    for (k = 0; k < BUSY_SHOWN && n; ++k) {
        for (most = 0, i = 1; i < n; ++i) {
            if (last[i].ms > last[most].ms) {
                most = i;
            }
        }
        if (!last[most].ms) {
            break;
        }
        rpt_s(k ? ", " : " ");
        e.size = sizeof e;
        h = busy_state.snap(2 | 0x40000000, 0);
        if (h != INVALID_HANDLE_VALUE) {
            for (more = busy_state.process(h, &e); more && e.id != last[most].owner;
                 more = busy_state.process_next(h, &e)) {
            }
            if (more) {
                wide(e.name, 260);
            }
            busy_state.close(h);
        }
        rpt_s(" ");
        rpt_u(last[most].ms);
        rpt_s(" ms");
        last[most].ms = 0;
    }
    rpt_s(n ? "" : " (no list on this unit)");
    rpt_s("; the navigation let CarPlay go first ");
    rpt_u(aside_state.times);
    rpt_s(" times, threads ");
    rpt_u(aside_state.most);
    rpt_s(", refused ");
    rpt_u(aside_state.failed);
    rpt_nl();
    busy_state.t_first = 0;
}

static int is_navigation(const WCHAR *name) {
    static const WCHAR NAVIGATION[] = L"nngnavi.exe";
    u32 i;
    for (i = 0; NAVIGATION[i] && (name[i] | 32) == (NAVIGATION[i] | 32); ++i) {
    }
    return !NAVIGATION[i] && !name[i];
}

// On the window thread: 1 = CarPlay is on the screen, 0 = the car needs its navigation as it was. The navigation is not
// ended: the menu of the factory would start it again. A thread that the navigation itself changed meanwhile is left
// alone. Nothing of this is stored: after a restart of the unit all is as before.
static void aside(u32 on) {
    ProcessEntry p;
    ThreadEntry e;
    HANDLE h, t;
    u32 owner = 0;
    i32 was;
    int more;
    if (on == aside_state.on || (on && !busy_state.t_first)) {
        return;
    }
    aside_state.on = on;
    while (!on && aside_state.n) {
        t = aside_state.t[--aside_state.n];
        if (CeGetThreadPriority(t) == ASIDE_LAST) {
            CeSetThreadPriority(t, aside_state.was[aside_state.n]);
        }
        CloseHandle(t);
    }
    if (!on || !busy_state.thread_next || (h = busy_state.snap(4 | 2 | 0x40000000, 0)) == INVALID_HANDLE_VALUE) {
        return;
    }
    p.size = sizeof p;
    for (more = busy_state.process(h, &p); more && !owner; more = busy_state.process_next(h, &p)) {
        owner = is_navigation(p.name) ? p.id : 0;
    }
    e.size = sizeof e;
    for (more = owner && busy_state.thread(h, &e); more && aside_state.n < ASIDE_THREADS;
         more = busy_state.thread_next(h, &e)) {
        if (e.owner != owner || !(t = OpenThread(0, FALSE, e.id))) {
            continue;
        }
        was = CeGetThreadPriority(t);
        // its own priority once more first: what cannot be given back later is not taken away
        if (was >= ASIDE_LAST || !CeSetThreadPriority(t, was) || !CeSetThreadPriority(t, ASIDE_LAST)) {
            aside_state.failed += was != ASIDE_LAST;
            CloseHandle(t);
            continue;
        }
        aside_state.t[aside_state.n] = t;
        aside_state.was[aside_state.n++] = was;
    }
    busy_state.close(h);
    ++aside_state.times;
    aside_state.most = aside_state.n > aside_state.most ? aside_state.n : aside_state.most;
}
