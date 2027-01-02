// CarPlay that stays on the unit: the window with Install and Uninstall, and what the installed program needs.
//
// Part of cplive.c. One program with three roles, decided by its own name:
// - ULC2_recovery.exe on a USB stick: the unit starts it when the stick is plugged in. It shows the window.
// - DevHealth60.exe on the unit: the unit starts it each time, if it is there. It works without questions.
// - any other name: started by hand from a stick, for development.
// Installing adds one program and one folder. It replaces no file of the factory and does not touch the registry.
// Uninstalling deletes exactly those two.
//
// Emergency brake: the installed program counts its starts in a file, and sets the count back to 0 after ten seconds
// without trouble. After three starts that did not get that far it does nothing for one time. So even a program that
// freezes the unit leaves a start in which it can be removed.
//
// Copyright (c) 2026 ewblom. Licence: GPL-3.0, see the file LICENSE. Sources of others: THIRD_PARTY_NOTICES.md.

#define PROGRAM  L"\\Storage Card3\\DevHealth60.exe"
#define HOME     L"\\Storage Card3\\CarPlay\\"
#define HOME_DIR L"\\Storage Card3\\CarPlay"
#define RUNS     L"cplive runs" // exists as long as CarPlay runs
#define QUIT     L"cplive quit" // set: the installed program shall end
#define REPORT   WNAME L"_report.txt"
#define FAILED   WNAME L"_failed.txt" // of the last start without a picture
#define FILE_MAX (2u << 20)
#define GOOD_MS  10000u
#define TRIES    3
#define BOX_W    560
#define BOX_H    300
#define BOX_X    ((i32)(WIDTH - BOX_W) / 2)
#define BOX_Y    ((i32)(HEIGHT - BOX_H) / 2)

static HANDLE quit_event;

// ---- the installed program ------------------------------------------------------------------------------------------
static int quitting(void) {
    return installed && !WaitForSingleObject(quit_event, 0);
}

static int brake_store(u8 n) {
    return store(HOME, L"starts.bin", &n, 1);
}

// 0 = do nothing this time
static int brake_free(void) {
    u8 n = 0;
    load(L"starts.bin", &n, 1);
    if (n >= TRIES) {
        brake_store(TRIES - 1);
        return 0;
    }
    return brake_store(n + 1);
}

// Called again and again once CarPlay may be used.
static void brake_good(void) {
    static u32 t, done;
    t = t ? t : GetTickCount();
    if (installed && !done && age(t) > GOOD_MS) {
        done = 1;
        brake_store(0);
    }
}

// MicomManager starts the factory menu only when it finds no window of that name, so ours must come later.
static void menu_wait(void) {
    while (!FindWindowW(MENU_CLASS, NULL) && !quitting()) {
        Sleep(500);
    }
    WaitForSingleObject(quit_event, 5000);
}

static int runs(void) {
    HANDLE h;
    int r;
    SetLastError(0);
    h = CreateEventW(NULL, FALSE, FALSE, RUNS);
    r = GetLastError() == 183;
    CloseHandle(h);
    return r;
}

static int start(void) {
    PROCESS_INFORMATION p;
    if (!CreateProcessW(PROGRAM, NULL, NULL, NULL, FALSE, 0, NULL, NULL, NULL, &p)) {
        return 0;
    }
    CloseHandle(p.hThread);
    CloseHandle(p.hProcess);
    return 1;
}

// ---- installing and removing ----------------------------------------------------------------------------------------
static u8 *file_data, *check_data;

static u32 slurp(const WCHAR *path, u8 *to) {
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD got = 0;
    if (f == INVALID_HANDLE_VALUE) {
        return 0;
    }
    if (!ReadFile(f, to, FILE_MAX, &got, NULL) || got == FILE_MAX) {
        got = 0;
    }
    CloseHandle(f);
    stir(got, 0);
    return got;
}

// Copies a file into the folder of `to` and reads it back.
static int copied(const WCHAR *from, const WCHAR *to, const WCHAR *name) {
    WCHAR p[MAX_PATH + 40];
    u32 n = slurp(from, file_data);
    if (!n || !store(to, name, file_data, n)) {
        return 0;
    }
    beside(to, name, p);
    return slurp(p, check_data) == n && !memcmp(file_data, check_data, n);
}

static int stopped(void) {
    u32 i;
    SetEvent(quit_event);
    for (i = 0; i < 100 && runs(); ++i) {
        Sleep(200);
    }
    return !runs();
}

// 1 = nothing of ours is left. Files that are not ours stay.
static int remove_all(void) {
    static const WCHAR *const NAMES[] = {L"new.exe",     L"cplay.dll",  L"identity.bin", L"pairing.bin",
                                         L"airplay.bin", L"starts.bin", REPORT,          FAILED};
    WCHAR p[MAX_PATH + 40];
    u32 i;
    // first the one that the unit starts
    if (here(PROGRAM) && !DeleteFileW(PROGRAM)) {
        return 0;
    }
    for (i = 0; i < sizeof NAMES / sizeof *NAMES; ++i) {
        beside(HOME, NAMES[i], p);
        DeleteFileW(p);
    }
    RemoveDirectoryW(HOME_DIR);
    return !here(HOME L"cplay.dll");
}

#define BUSY_TEXT L"Installing CarPlay\nPlease wait and leave the USB stick in."
static void box_say(const WCHAR *s);
static u32 sure; // the owner was told that nobody tried this software version yet

static int driver_says(const WCHAR *dll, DWORD question) {
    HANDLE h = RegisterDevice(L"CPL", 1, dll, question);
    if (h) {
        DeregisterDevice(h);
    }
    return h != NULL;
}

// from: this program on the stick. Next to it is the folder carplay with the other files.
static const WCHAR *install(const WCHAR *from) {
    WCHAR p[MAX_PATH + 40];
    u32 was = (u32)here(PROGRAM), ran = (u32)runs(), i, ok;
    // the keys belong to this unit: those that are there already stay
    static const WCHAR *const KEYS[][2] = {{L"carplay\\identity.bin", L"identity.bin"},
                                           {L"carplay\\pairing.bin", L"pairing.bin"},
                                           {L"carplay\\airplay.bin", L"airplay.bin"}};
    u32 made = 0;
    if (was && !here(HOME L"cplay.dll")) {
        return L"Not installed\nAnother program already uses this place. Nothing was changed.";
    }
    if (!stopped()) {
        return L"CarPlay is busy\nSwitch the car off and on, then try again.";
    }
    beside(from, L"carplay\\cplay.dll", p);
    if (!here(p)) {
        return L"Not installed\nThe folder carplay on the USB stick is not complete.";
    }
    if (!driver_says(p, CPL_CHECK_ONLY)) {
        return L"Not installed\nThis unit has other hardware and is not supported.";
    }
    if (!sure && !driver_says(p, CPL_TRIED)) {
        sure = 1;
        return L"Not tried yet on this software version\nTap Install again to try it, or Close to leave it.";
    }
    beside(from, KEYS[0][0], p);
    if (!here(p) && !here(HOME L"identity.bin")) {
        // before anything is written: this takes long, and the car may be switched off meanwhile
        box_say(L"Making your own keys\nThis can take a few minutes. Leave the car and the USB stick as they are.");
        mbedtls_memory_buffer_alloc_init(pool, sizeof pool);
        CeSetThreadPriority(CE_CURTHREAD, 252); // below the programs of the car: the camera, the menu, the radio
        if (!(made = identity_make())) {
            return L"Not installed\nThe keys could not be made. Nothing was changed.";
        }
        box_say(BUSY_TEXT);
    }
    beside(from, L"carplay\\cplay.dll", p);
    CreateDirectoryW(HOME_DIR, NULL);
    ok = (u32)copied(p, HOME, L"cplay.dll");
    if (ok && made) {
        ok = (u32)store(HOME, L"identity.bin", idfile, made) && slurp(HOME L"identity.bin", check_data) == made &&
             !memcmp(check_data, idfile, made);
    }
    // new keys do not fit a pairing from the stick
    for (i = 0; ok && !made && i < sizeof KEYS / sizeof *KEYS; ++i) {
        WCHAR to[MAX_PATH + 40];
        beside(from, KEYS[i][0], p);
        beside(HOME, KEYS[i][1], to);
        ok = here(to) || !here(p) || copied(p, HOME, KEYS[i][1]);
    }
    // the program itself comes last and in one step, so that the unit never starts half of it
    ok = ok && copied(from, HOME, L"new.exe") && brake_store(0) && (!was || DeleteFileW(PROGRAM)) &&
         MoveFileW(HOME L"new.exe", PROGRAM);
    if (!ok) {
        return remove_all() ? L"Not installed\nThe files could not be written. Nothing was left behind."
                            : L"Not installed\nThe files could not be written. Choose Uninstall to clean up.";
    }
    EventModify(quit_event, 2); // 2: not set any more
    if (!ran) {
        start();
    }
    // also when it was started: in the car it took the iPhone only after the unit had been off completely
    return L"CarPlay is installed\nTake out the stick, and let the unit go off completely once.";
}

static const WCHAR *uninstall(void) {
    if (!here(PROGRAM) && !here(HOME L"cplay.dll")) {
        return L"CarPlay is not installed\nNothing was changed.";
    }
    if (here(PROGRAM) && !here(HOME L"cplay.dll")) {
        return L"Not removed\nThis program is not CarPlay. Nothing was changed.";
    }
    if (!stopped() || !remove_all()) {
        return L"CarPlay is busy\nSwitch the car off and on, then try again.";
    }
    return L"CarPlay was removed\nTake out the USB stick, then switch the car off and on once.";
}

// ---- the window -----------------------------------------------------------------------------------------------------
typedef struct {
    const WCHAR *text;
    RECT r;
} Button;

// Close is the last one, and the only one when the work is done
static const Button CHOICES[] = {
    {L"Install", {30, 206, 190, 266}}, {L"Uninstall", {200, 206, 360, 266}}, {L"Close", {370, 206, 530, 266}}};

static struct {
    const WCHAR *volatile text;
    const WCHAR *stick;
    volatile u32 state; // 0 the question, 1 working, 2 done
    u32 closed;
    HWND wnd;
} box_state;

static void box_say(const WCHAR *s) {
    box_state.text = s;
    InvalidateRect(box_state.wnd, NULL, FALSE);
}

// The work has a thread of its own, so that the window still makes room for the camera.
static DWORD box_work(void *remove) {
    const u32 was = sure;
    const WCHAR *s = remove ? uninstall() : install(box_state.stick);
    box_state.state = sure == was ? 2 : 0;
    box_say(s);
    return 0;
}

static void box_paint(HANDLE d) {
    RECT all = {0, 0, BOX_W, BOX_H}, in = {2, 2, BOX_W - 2, BOX_H - 2}, r;
    u32 i;
    paint(d, &all, GREEN);
    paint(d, &in, RGB(0, 0, 0));
    picture(d, (BOX_W - LOGO) / 2, 16, LOGO, LOGO_PIXELS);
    stage_text(d, box_state.text, 116, 154, BOX_W);
    for (i = box_state.state ? 2 : 0; box_state.state != 1 && i < 3; ++i) {
        r = CHOICES[i].r;
        paint(d, &r, i ? RGB(44, 50, 60) : RGB(30, 150, 62));
        r.top += 16;
        text(d, CHOICES[i].text, -1, &r, 24, RGB(255, 255, 255));
    }
}

static i32 box_proc(HWND h, u32 m, u32 wp, i32 lp) {
    PAINTSTRUCT ps;
    i32 x = (i16)(lp & 0xFFFF), y = (i16)((u32)lp >> 16);
    u32 i;
    HANDLE t;
    if (m == WM_ERASEBKGND) {
        return 1;
    }
    if (m == WM_PAINT) {
        box_paint(BeginPaint(h, &ps));
        EndPaint(h, &ps);
        return 0;
    }
    if (m != WM_LBUTTONUP) {
        return DefWindowProcW(h, m, wp, lp);
    }
    stir((u32)lp, m);
    for (i = box_state.state ? 2 : 0; box_state.state != 1 && i < 3; ++i) {
        const RECT *r = &CHOICES[i].r;
        if (x < r->left || x >= r->right || y < r->top || y >= r->bottom) {
            continue;
        }
        if (i == 2) {
            box_state.closed = 1;
            return 0;
        }
        box_state.state = 1;
        box_say(i ? L"Removing CarPlay\nPlease wait" : BUSY_TEXT);
        // 0x10000: the size is the whole stack, not only its first part
        t = CreateThread(NULL, 256 * 1024, box_work, i ? (void *)1 : NULL, 0x10000, NULL);
        if (t) {
            CloseHandle(t);
        } else {
            box_state.state = 2;
            box_say(L"Out of memory\nNothing was changed. Switch the car off and on, then try again.");
        }
        return 0;
    }
    return 0;
}

// For the developer: each report of the installed program gets a name of its own on the stick.
static int report_out(const WCHAR *stick, const WCHAR *report) {
    WCHAR name[] = L"carplay\\report_1.txt", p[MAX_PATH + 40];
    const u32 digit = sizeof L"carplay\\report_" / 2 - 1;
    for (; name[digit] < '9'; ++name[digit]) {
        beside(stick, name, p);
        if (!here(p)) {
            break;
        }
    }
    return here(report) && copied(report, stick, name);
}

// from: this program on the stick
static void installer(const WCHAR *from) {
    WNDCLASSW wc;
    MSG m;
    HWND h;
    u32 seen = 1, camera;
    SetLastError(0);
    h = FindWindowW(L"CarPlayInstall", NULL);
    file_data = VirtualAlloc(NULL, FILE_MAX, MEM_COMMIT, PAGE_READWRITE);
    check_data = VirtualAlloc(NULL, FILE_MAX, MEM_COMMIT, PAGE_READWRITE);
    if (h || !file_data || !check_data) {
        return;
    }
    report_out(from, HOME REPORT);
    if (report_out(from, HOME FAILED)) {
        DeleteFileW(HOME FAILED); // once is enough
    }
    box_state.stick = from;
    box_state.text = here(PROGRAM) ? L"CarPlay is installed\nInstall again to update, or remove it."
                                   : L"CarPlay\nDo you want to install CarPlay on this unit?";
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = box_proc;
    wc.lpszClassName = L"CarPlayInstall";
    RegisterClassW(&wc);
    h = CreateWindowExW(WS_EX_TOPMOST, wc.lpszClassName, L"CarPlay", WS_POPUP | WS_VISIBLE, BOX_X, BOX_Y, BOX_W, BOX_H,
                        NULL, NULL, NULL, NULL);
    box_state.wnd = h;
    while (h && !box_state.closed) {
        // never in front of the reversing camera
        camera = (u32)camera_on();
        if (camera == seen) {
            seen = !camera;
            ShowWindow(h, camera ? SW_HIDE : SW_SHOW);
        }
        while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
            DispatchMessageW(&m);
        }
        MsgWaitForMultipleObjectsEx(0, NULL, 100, 0xFF, 0);
    }
}
