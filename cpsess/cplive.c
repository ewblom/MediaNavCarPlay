// cplive: CarPlay live on the unit's screen, with touch, sound, microphone and the buttons on the wheel.
//
// It stays in memory: every time the iPhone is plugged in CarPlay starts, next to the menu of the car. install.c
// explains how its name decides whether it installs or works from the unit. Next to it: cplay.dll, identity.bin,
// pairing.bin and, if there is one, airplay.bin. Written there: cplive_report.txt and the two pairings. The report
// never holds the iPhone's name, serial number, UDID or addresses.
//
// Copyright (c) 2026 ewblom. Licence: GPL-3.0, see the file LICENSE. Sources of others: THIRD_PARTY_NOTICES.md.

#define VIDEO_MAX (4u << 20)
#include "cplay.h"
#define REPORT_SIZE 262144 // several sessions
#include "report.h"
#include <string.h>
#define MBEDTLS_ALLOW_PRIVATE_ACCESS // message_repair in lock.c looks inside the library
#include "mbedtls/ssl.h"
#include "mbedtls/pk.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/sha512.h"
#include "mbedtls/sha1.h"
#include "mbedtls/aes.h"
#include "mbedtls/hkdf.h"
#include "mbedtls/chachapoly.h"
#include "mbedtls/base64.h"
#include "mbedtls/pem.h"
#include "mbedtls/memory_buffer_alloc.h"
#include "ssl_misc.h"
// In the car the iPhone connects within 0.3 seconds, and the first picture comes within 5. Only for the first time it
// may ask its owner in between, see OWNER.
#define TRUST_MS   45000u
#define OFFER_MS   30000u // the iPhone may ask its owner first
#define CONNECT_MS 20000u
#define PICTURE_MS 20000u // since the last request, and three times that in all
#define STILL_MS   4000u  // first without touching, then swiping: that gives the hardest pictures
#define RECORD_MS  20000u
#define SWIPE_MS   1200u

static HANDLE driver = INVALID_HANDLE_VALUE;
static CplStatus driver_status;

static volatile u32 live_beat; // the last sign of life of the thread that talks to the iPhone

static BOOL io(DWORD code, u32 pipe, u32 wait, void *data, u32 n, DWORD *got) {
    CplIo q;
    if (pipe == CPL_MUX) {
        live_beat = GetTickCount(); // only that thread uses this pipe
    }
    q.session = driver_status.session;
    q.pipe = pipe;
    q.wait_ms = wait;
    *got = 0;
    return DeviceIoControl(driver, code, &q, sizeof q, data, n, got, NULL);
}

static int status(void) {
    DWORD got = 0;
    return DeviceIoControl(driver, CPL_STATUS, NULL, 0, &driver_status, sizeof driver_status, &got, NULL) &&
           got == sizeof driver_status;
}

// What the driver noted since the last time goes into the report. 1 = there was something
static int driver_notes(void) {
    static char t[CPL_TEXT_MAX];
    DWORD got = 0, i;
    if (!DeviceIoControl(driver, CPL_TEXT, NULL, 0, t, sizeof t, &got, NULL) || !got) {
        return 0;
    }
    rpt_sec("Driver");
    for (i = 0; i < got && i < sizeof t; ++i) {
        rpt_c(t[i]);
    }
    return 1;
}

static int offer(const u8 *p, u32 n);
#define ON_OFFER(p, n) offer(p, n)
#define IAP_LISTEN     0
static int trust_late(u32 t0);
#define TRUST_LATE(t0) trust_late(t0)
#include "mux.c"
#include "lock.c"
#include "chip.c"
#include "iap.c"
#include "ed25519.c"
#include "plist.c"
#include "net.c"
#include "air.c"
#define NAME  "cplive"
#define WNAME L"cplive"
#include "live.c"
#include "sound.c"

static WCHAR home[MAX_PATH + 1]; // this program, as started: \\MD\\carplay\\...\\cpsess.exe

static void beside(const WCHAR *exe, const WCHAR *name, WCHAR *to) {
    i32 i, last = 0;
    for (i = 0; exe[i]; ++i) {
        if (exe[i] == '\\') {
            last = i + 1;
        }
    }
    for (i = 0; i < last; ++i) {
        to[i] = exe[i];
    }
    while (*name) {
        to[i++] = *name++;
    }
    to[i] = 0;
}

static u32 load(const WCHAR *name, u8 *to, u32 max) {
    WCHAR p[MAX_PATH + 40];
    HANDLE f;
    DWORD got = 0;
    beside(home, name, p);
    f = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) {
        return 0;
    }
    if (!ReadFile(f, to, max, &got, NULL)) {
        got = 0;
    }
    CloseHandle(f);
    return got;
}

static BOOL store(const WCHAR *exe, const WCHAR *name, const void *b, DWORD n) {
    WCHAR p[2 * MAX_PATH + 40];
    HANDLE f;
    DWORD w = 0, k;
    BOOL ok = TRUE;
    beside(exe, name, p);
    f = CreateFileW(p, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) {
        return FALSE;
    }
    for (; ok && n; n -= k, b = (const u8 *)b + k) {
        k = n > 65536 ? 65536 : n;
        ok = WriteFile(f, b, k, &w, NULL) && w == k;
    }
    if (!FlushFileBuffers(f)) {
        ok = FALSE;
    }
    if (!CloseHandle(f)) {
        ok = FALSE;
    }
    return ok;
}

static BOOL here(const WCHAR *exe) {
    return GetFileAttributesW(exe) != 0xFFFFFFFFu;
}

static BOOL save_at(const WCHAR *exe) {
    static u8 rec[8 + 4 + sizeof phone_key];
    u8 a[8 + 32 + 4 + 128];
    if (!here(exe)) {
        return FALSE; // only where this program is: on the stick, or in our folder on the unit
    }
    if (new_pairing) {
        memcpy(rec, "CPPR1\0\0\0", 8);
        memcpy(rec + 8, &phone_key_length, 4);
        memcpy(rec + 12, phone_key, phone_key_length);
        if (!store(exe, L"pairing.bin", rec, 12 + phone_key_length)) {
            return FALSE;
        }
    }
    if (own_identity.fresh && own_identity.phones) {
        memcpy(a, "CPAP1\0\0\0", 8);
        memcpy(a + 8, own_identity.seed, 32);
        memcpy(a + 40, &own_identity.phones, 4);
        memcpy(a + 44, own_identity.phone, 32 * own_identity.phones);
        if (!store(exe, L"airplay.bin", a, 44 + 32 * own_identity.phones)) {
            return FALSE;
        }
    }
    return store(exe, WNAME L"_report.txt", report_text, report_length);
}

// The stick may come back under another name, for example \\MD2. Then the same folder is looked for in all folders of
// the root.
static BOOL on_stick(BOOL (*f)(const WCHAR *)) {
    static FINDDATA fd;
    static WCHAR p[2 * MAX_PATH + 4];
    HANDLE h;
    i32 i, k, rest = 1;
    BOOL ok = FALSE;
    if (f(home)) {
        return TRUE;
    }
    while (home[rest] && home[rest] != '\\') {
        ++rest;
    }
    if (!home[rest]) {
        return FALSE;
    }
    h = FindFirstFileW(L"\\*", &fd);
    if (h == INVALID_HANDLE_VALUE) {
        return FALSE;
    }
    do {
        p[0] = '\\';
        for (i = 1, k = 0; fd.cFileName[k] && k < MAX_PATH;) {
            p[i++] = fd.cFileName[k++];
        }
        for (k = rest; home[k] && i < 2 * MAX_PATH;) {
            p[i++] = home[k++];
        }
        p[i] = 0;
        ok = f(p);
    } while (!ok && FindNextFileW(h, &fd));
    FindClose(h);
    return ok;
}

static BOOL save(void) {
    return on_stick(save_at);
}

static void box(const WCHAR *s) {
    // what is installed never asks and never tells
    if (installed) {
        return;
    }
    MessageBoxW(NULL, s, WNAME, MB_OK | MB_TOPMOST | MB_SETFOREGROUND);
}

#define HOW \
    L"\n\n1. Unplug the iPhone\n2. Put the USB stick back\n3. Wait 10 seconds, then tap OK\n\nSaving can take a minute."
#define NEXT // shown on the screen of CarPlay as well
static const WCHAR *result_text = L"The iPhone was not found." NEXT;
static u8 pool[1024 * 1024] __attribute__((aligned(16)));

#include "identity.c"
#include "install.c"

// ---- accepting the offer --------------------------------------------------------------------------------------------
static struct {
    u32 t_offer, t_start, starts;
    u8 want, away;
} offer_state;

static int offer(const u8 *p, u32 left) {
    const u8 *d, *e;
    u32 id, n, m;
    int yes = 1;
    while (next_param(&p, &left, &id, &d, &n)) {
        if (id == 0) {
            while (next_param(&d, &n, &id, &e, &m)) {
                if (id == 0 && m == 1) {
                    yes = e[0] != 0;
                }
            }
        }
    }
    rpt_s(yes ? "  over the cable: yes" : "  over the cable: not now");
    rpt_nl();
    offer_state.want = (u8)yes;
    offer_state.away = !yes;
    if (!offer_state.t_offer) {
        offer_state.t_offer = GetTickCount();
    }
    return 1;
}

static u32 hx(char *t, u32 v, u32 digit_count) {
    u32 i;
    for (i = 0; i < digit_count; ++i) {
        u32 d = v >> 4 * (digit_count - 1 - i) & 15;
        t[i] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
    }
    return digit_count;
}

static int start_session(void) {
    char ip[40], mac[18], pub[65];
    u32 i, k, g;
    u8 port[4];
    // fe80::xxxx:xxxx:xxxx:xxxx
    memcpy(ip, "fe80:", 5);
    k = 5;
    for (i = 8; i < 16; i += 2) {
        ip[k++] = ':';
        k += hx(ip + k, be16(net.ip + i), 4);
    }
    ip[k] = 0;
    for (i = 0; i < 6; ++i) {
        hx(mac + 3 * i, net.mac[i], 2);
        mac[3 * i + 2] = ':';
    }
    mac[17] = 0;
    for (i = 0; i < 32; ++i) {
        hx(pub + 2 * i, own_identity.pub[i], 2);
    }
    pub[64] = 0;
    put32(port, PORT_CTL);
    m_begin(0x4301);
    g = m_group(0);
    m_text(0, ip);
    m_end(g);
    m_param(2, port, 4);
    m_text(3, mac);
    m_text(4, pub);
    m_text(5, "950.7.1");
    offer_state.want = 0;
    ++offer_state.starts;
    offer_state.t_start = GetTickCount();
    return m_send();
}

// ---- the session: one loop for the control service, the network and the touches -------------------------------------
// Always with a fresh clock: a time stamp may be newer than one read at the start of the round.
static u32 age(u32 t) {
    return GetTickCount() - t;
}

#define HURRY (live.down || touch_queue.n || slide.left || mic_state.on)
// Every request to the driver costs time that the decoder needs. During a session the control service has little to
// say, so one look in a while is enough. And the network is asked once per round, with a wait: data ends that at once.
#define CONTROL_MS 50u
#define ROUND_MS   10u
#define QUICK_MS   4u // a finger or the microphone cannot wait long

#define OWNER (new_pairing || own_identity.fresh || !own_identity.phones ? 3u : 1u)

static u32 t_plug; // since when the iPhone is there, or since its owner was last needed

// The iPhone waits for its owner, perhaps locked in a pocket. That may last as long as it likes: the menu of the car
// comes back meanwhile, and CarPlay opens as soon as the iPhone goes on.
static int put_away; // by owner_wait, not by the driver of the car

static void owner_wait(void) {
    t_plug = GetTickCount();
    live_stage(L"Waiting for your iPhone\nUnlock it. If it asks, allow the connection.");
    if (!live.hidden && age(live.t_front) > OFFER_MS) {
        put_away = 1;
        live_show(0);
    }
}

static void owner_done(void) {
    if (put_away) {
        put_away = 0;
        live_show(1);
    }
}

static int trust_late(u32 t0) {
    if (age(t0) > TRUST_MS) {
        owner_wait();
    }
    return live.leave;
}

static const char *play(void) {
    u32 hello = 0, note = 0, control = 0, said = 0, open;
    int r;
    for (;;) {
        if (!airplay.t_connect || age(control) >= CONTROL_MS) {
            control = GetTickCount();
            if (!iap_step(0)) {
                return "the control service ended";
            }
        }
        if (!iap_link.up) {
            if (age(iap_t0) > 10000) {
                return "no sign-in";
            }
        } else if (run_stage < A_OK && age(iap_t0) > 40000) {
            return "the sign-in took too long";
        }
        if (run_stage >= A_FAILED) {
            return "no sign-in";
        }
        if (age(note) >= 500 && !airplay.t_connect) {
            note = GetTickCount();
            net_notes();
        }
        if (age(hello) >= 1000 && !airplay.t_connect) {
            hello = GetTickCount();
            net_hello();
        }
        if (airplay.t_connect) {
            offer_state.want = 0; // another offer during the session changes nothing
        }
        if (run_stage == A_OK && offer_state.want) {
            if (!offer_state.t_start) {
                offer_state.t_offer = GetTickCount(); // it may have said "not now" long before
                live_stage(L"Starting CarPlay\nIf your iPhone asks, allow it.");
                owner_done();
            }
            if (!start_session()) {
                return "the start could not be sent";
            }
        }
        open = net_count.first ? net_count.first : net.first_tx;
        // An iPhone may miss its own first try while the network is still closed. Then it waits for a second start.
        if (offer_state.t_start && !offer_state.want && !airplay.t_connect && !offer_state.away &&
            offer_state.starts < 4 &&
            age(offer_state.t_start) >
                (offer_state.starts == 1 && open && (i32)(open - offer_state.t_start) > 0 && age(open) > 2000
                     ? 0u
                     : 15000u)) {
            offer_state.want = 1;
        }
        r = net_poll(CPL_NCM_A, !airplay.t_connect || HURRY ? QUICK_MS : ROUND_MS, 1);
        if (r < 0) {
            return "the iPhone left the USB link";
        }
        tcp_tick();
        air_tick();
        if (!said && (net_count.first || net.first_tx)) {
            said = 1;
            rpt_s("the network is open: ");
            rpt_s(net_count.first ? "the iPhone sends" : "the iPhone takes our data");
            rpt_nl();
        }
        if (run_stage == A_OK && !offer_state.t_start && age(iap_heard) > OFFER_MS) {
            owner_wait();
        }
        if (offer_state.t_start && !airplay.t_connect && age(offer_state.t_offer) > OWNER * CONNECT_MS + 15000) {
            return "the iPhone did not connect";
        }
        if (airplay.t_connect && !video.frames &&
            (age(airplay.t_active) > OWNER * PICTURE_MS || age(airplay.t_connect) > 3 * OWNER * PICTURE_MS)) {
            return "no picture came";
        }
        live_beat = GetTickCount();
        if (live.leave) {
            return NULL;
        }
        if (!live_step()) {
            return "a touch could not be sent";
        }
        // the iPhone may open a new one
        if (video.ended && age(video.t_end) > 10000) {
            return "the video ended";
        }
        if (airplay.closed) {
            return "the iPhone ended the session";
        }
    }
}

static void since(const char *what, u32 t) {
    if (t) {
        rpt_s(what);
        rpt_u(t - offer_state.t_start);
        rpt_s(" ms");
    }
}

static void when(const char *what, u32 t) {
    i32 d = (i32)(t - offer_state.t_start);
    if (t) {
        rpt_s(what);
        if (d < 0) {
            rpt_s("-");
            d = -d;
        }
        rpt_u((u32)d);
        rpt_s(" ms");
    }
}

// Sometimes the iPhone breaks off within two seconds, at any step before the sign-in is done, and the reason is not
// known. New connections over the same USB link may work then, after a pause.
#define ATTEMPTS   5u
#define STOP_ASKED live.leave
static u32 tries_left;
static int declined; // by its owner: then not again before the next plug-in
// When all tries over one link fail, or the session ends although the cable is still in, the driver lets the iPhone go
// and takes it again, as if somebody had plugged it in once more. Not for ever: then the screen says what to do.
#define ROUNDS   3u
#define LIMIT_MS 120000u
#define LINK_MS  30000u // no new try over the same link after that: a new link promises more
#define LONG_MS  60000u // CarPlay ran so long: what happens now is a new trouble
static u32 rounds;
#define LAST_ROUND (rounds == ROUNDS)

// 1 = the iPhone broke off before the sign-in was done, and there are tries left
static int session_run(Stream *car) {
    HANDLE t;
    const char *why;
    u32 i;
    if (!(t = net_start())) {
        result_text = L"The network over USB did not start." NEXT;
        return 0;
    }
    if (!iap_begin(car)) {
        net_end(t);
        return 1;
    }
    bio_wait = 0;
    why = play();
    bio_wait = 100;
    for (i = 0; i < TCPS; ++i) {
        tcp_reset((int)i);
    }
    if (why && tries_left && run_stage < A_OK && age(iap_t0) < 15000) {
        rpt_s("STOPPED: ");
        rpt_s(why);
        rpt_nl();
        net_end(t);
        return 1;
    }
    rpt_sec("Result");
    if (why) {
        rpt_s("STOPPED: ");
        rpt_s(why);
        rpt_nl();
    }
    rpt_s(video.frames          ? "PICTURES RECEIVED: "
          : airplay.setup       ? "SESSION SET UP, no picture"
          : airplay.have_shared ? "PAIRED FOR CARPLAY, no session"
          : airplay.t_connect   ? "CONNECTED, not paired"
          : run_stage == A_OK   ? "SIGNED IN, no connection"
                                : "NOT SIGNED IN");
    if (video.frames) {
        rpt_u(video.frames);
        rpt_s(" in ");
        rpt_u(video.last - video.first);
        rpt_s(" ms");
    }
    rpt_nl();
    if (video.frames) {
        rpt_s("video: ");
        rpt_u(video.bytes);
        rpt_s(" bytes, largest picture ");
        rpt_u(video.big);
        rpt_s(", settings ");
        rpt_u(video.configs);
        rpt_s(", other ");
        rpt_u(video.other);
        rpt_s(", decrypting took ");
        rpt_u(video.decrypt_us / 1000);
        rpt_s(" ms");
        rpt_nl();
    }
    if (offer_state.t_start) {
        rpt_s("after the last start message: ");
        since("connected ", airplay.t_connect);
        since(", verified ", airplay.t_verified);
        since(", set up ", airplay.t_setup);
        since(", first picture ", video.first);
        rpt_s(", starts sent ");
        rpt_u(offer_state.starts);
        rpt_nl();
    }
    rpt_s("requests ");
    rpt_u(airplay.requests);
    rpt_s(", record ");
    rpt_u(airplay.record);
    rpt_s(", touches ");
    rpt_u(event_channel.sent);
    rpt_s(" answered ");
    rpt_u(event_channel.answers);
    rpt_s(" refused ");
    rpt_u(event_channel.refused);
    rpt_s(", clock questions ");
    rpt_u(airplay.timing_sent);
    rpt_s(" answered ");
    rpt_u(airplay.timing_got);
    rpt_nl();
    net_report("network 0");
    rpt_s("our blocks: sent ");
    rpt_u(net.tx_ok);
    rpt_s(", failed ");
    rpt_u(net.tx_bad);
    if (net.tx_bad) {
        rpt_s(" (error ");
        rpt_u(net.tx_err);
        rpt_s(")");
    }
    rpt_s(", dropped ");
    rpt_u(net.lost);
    rpt_nl();
    if (offer_state.t_start) {
        rpt_s("from the last start message: ");
        when("first block taken ", net.first_tx);
        when(", last ", net.last_tx);
        when(", first one refused ", net.first_bad);
        when(", first block from the iPhone ", net_count.first);
        rpt_nl();
    }
    net_notes();
    sound_end();
    live_report();
    sound_report();
    if (live.shown) {
        result_text = L"CarPlay has ended." NEXT;
    } else if (video.frames) {
        result_text = L"The picture came, but it could not be shown." NEXT;
    } else if (airplay.t_connect) {
        result_text = L"CarPlay started, but no picture came." NEXT;
    } else if (run_stage == A_OK) {
        result_text = L"The sign-in worked, but CarPlay did not start." NEXT;
    } else {
        result_text = L"The sign-in stopped before the end." NEXT;
    }
    Sleep(200);
    net_end(t);
    return 0;
}

// From the first connection to the end of the session. 1 = broken off early, worth another try
static int attempt(void) {
    static Stream lock, car;
    static u32 failures;
    u32 n;
    int r, again = 1;
    const char *v, *why;
    result_text = L"The connection to the iPhone failed." NEXT;
    run_stage = 0;
    // The pairing service of the iPhone accepts the empty messages of whole_words, but another iOS may not. So every
    // other try goes without them.
    whole_words = !(tries_left & 1);
    if (!(lock.c = conn_open(62078))) {
        goto end;
    }
    ask("GetValue");
    a_str("Key", "ProductVersion", 14);
    if (!answer(&lock)) {
        goto end;
    }
    v = value("Value", &n);
    rpt_s("iOS ");
    if (v) {
        clean((const u8 *)v, n > 12 ? 12 : n);
    }
    rpt_nl();
    rpt_sec("Pairing and encryption");
    live_stage(L"Connecting\nKeep your iPhone unlocked. If it asks, tap Trust.");
    r = -1;
    if (phone_key_length) {
        rpt_s("pairing.bin found");
        rpt_nl();
        r = session(&lock);
        if (r < 0) {
            rpt_s("the iPhone does not know this pairing any more");
            rpt_nl();
        }
        failures = r ? 0 : failures + 1;
        if (LAST_ROUND && failures >= 3) {
            rpt_s("the saved pairing never works: next time a new one");
            rpt_nl();
            phone_key_length = 0;
        }
    }
    if (r < 0) {
        result_text = L"Pairing with the iPhone failed." NEXT;
        why = pair(&lock);
        if (why) {
            declined = !strcmp(why, "denied") || !strcmp(why, "refused") || !strcmp(why, "no tap");
            again = !declined;
            if (!strcmp(why, "denied")) {
                result_text = L"Trust was declined on the iPhone." NEXT;
            }
            if (!strcmp(why, "no tap")) {
                result_text = L"Nobody tapped Trust on the iPhone." NEXT;
            }
            goto end;
        }
        owner_done();
        r = session(&lock);
        again = !r;
    }
    result_text = L"Paired, but the encrypted connection failed." NEXT;
    if (r <= 0) {
        goto end;
    }
    result_text = L"Encryption works, but the CarPlay service did not start." NEXT;
    if (!service(&lock, &car, "com.apple.carkit.service")) {
        goto end;
    }
    rpt_s("com.apple.carkit.service is open");
    rpt_nl();
    rpt_sec("Sign-in and CarPlay session");
    live_stage(L"Starting CarPlay\nIf your iPhone asks, allow it.");
    result_text = L"The sign-in stopped before the end." NEXT;
    whole_words = 0; // the CarPlay service hangs up at an empty message
    again = session_run(&car);
end:
    if (car.c) {
        stream_close(&car);
    }
    if (lock.c) {
        stream_close(&lock);
    }
    return again && !mux.dead;
}

static void run(void) {
    u32 i, t0, wait = 1000, session_number;
    size_t used = 0, blocks = 0;
    rpt_sec("Waiting for the iPhone (90 seconds)");
    for (i = 0; i < 450; ++i) {
        if (!status()) {
            rpt_s("status failed");
            rpt_nl();
            return;
        }
        if (driver_status.state == CPL_S_READY || driver_status.state == CPL_S_CONFIG_FAILED) {
            break;
        }
        if (live.leave) {
            result_text = L"Stopped." NEXT;
            return;
        }
        Sleep(200);
    }
    rpt_s("state ");
    rpt_u(driver_status.state);
    rpt_s(" (6 = ready), configurations ");
    rpt_u(driver_status.configs);
    rpt_s(", USB error ");
    rpt_u(driver_status.last_error);
    rpt_nl();
    if (driver_status.state == CPL_S_WAITING) {
        return;
    }
    result_text = L"The iPhone was found, but CarPlay mode did not start." NEXT;
    if (driver_status.state != CPL_S_READY) {
        return;
    }
    result_text = L"The connection to the iPhone failed." NEXT;
    t0 = GetTickCount();
    rpt_sec("Connection");
    live_stage(L"Connecting");
    if (!mux_start()) {
        return;
    }
    rpt_s("usbmux is up");
    rpt_nl();
    session_number = driver_status.session;
    block_number = repaired = 0;
    for (tries_left = ATTEMPTS - 1; attempt() && tries_left && age(t0) < LINK_MS; --tries_left, wait *= 2) {
        rpt_s("the iPhone broke off: new connections after ");
        rpt_u(wait);
        rpt_s(" ms, tries left ");
        rpt_u(tries_left);
        rpt_nl();
        live_stage(L"Connecting");
        for (i = 0; i < wait && !STOP_ASKED; i += 100) {
            Sleep(100);
        }
        // unplugged meanwhile: what is plugged in now gets a session of its own
        if (STOP_ASKED || !status() || driver_status.state != CPL_S_READY || driver_status.session != session_number) {
            break;
        }
    }
    status();
    rpt_s("time ");
    rpt_u(GetTickCount() - t0);
    rpt_s(" ms, USB error ");
    rpt_u(driver_status.last_error);
    rpt_nl();
    mbedtls_memory_buffer_alloc_max_get(&used, &blocks);
    rpt_s("damaged bytes in encrypted messages: repaired ");
    rpt_u(repaired);
    rpt_nl();
    rpt_s("memory for encryption: at most ");
    rpt_u(used);
    rpt_s(" bytes");
    rpt_nl();
}

static int hopeless; // no window or no memory: the next iPhone would not help

static const WCHAR *sad_text(const WCHAR *s) {
    static WCHAR t[200];
    const WCHAR *more = L"\nUnplug your iPhone, wait a moment and plug it in again.";
    u32 n = 0;
    while (*s && n < 100) {
        t[n++] = *s++;
    }
    while (*more) {
        t[n++] = *more++;
    }
    t[n] = 0;
    return t;
}

static int stay_away;      // the menu of the car was in front when the session ended: it stays there
static u32 plugged, by_us; // the session numbers of the driver: of the iPhone now, and of our last plug-in by software

static int plug_again(const char *reason) {
    DWORD got;
    BOOL ok = DeviceIoControl(driver, CPL_AGAIN, NULL, 0, NULL, 0, &got, NULL);
    rpt_s(reason);
    rpt_s(ok ? ": plugged in again by software" : ": it could not be plugged in by software, error ");
    if (!ok) {
        rpt_u(GetLastError());
    }
    rpt_nl();
    if (ok && status()) {
        by_us = driver_status.session;
    }
    return ok;
}

// 1 = the iPhone was plugged in again by software, so a new session follows
static int once_more(void) {
    u32 i;
    if (live.leave || declined) {
        return 0;
    }
    if (live.shown) {
        t_plug = GetTickCount();
        if (age(draw.t_first) > LONG_MS) {
            rounds = 0;
        }
    }
    if (LAST_ROUND || age(t_plug) >= LIMIT_MS) {
        return 0;
    }
    // when the cable is pulled out, the data ends first and the driver hears of it a moment later
    for (i = 0; i < 15; ++i) {
        if (!status() || driver_status.session != plugged || driver_status.state == CPL_S_WAITING) {
            return 0;
        }
        Sleep(100);
    }
    ++rounds;
    stay_away = live.hidden && !put_away;
    return plug_again("the iPhone is still there");
}

static DWORD work(void *x) {
    u32 i;
    put_away = 0;
    if (live_start()) {
        if (stay_away) {
            stay_away = 0;
            live_show(0);
        }
        sound_start();
        run();
        // the message goes as soon as the iPhone is unplugged
        if (!once_more() && !live.shown && !live.leave) {
            live.sad = 1;
            live_stage(sad_text(result_text));
            owner_done();
            for (i = 0; i < 60 && status() && driver_status.session == plugged; ++i) {
                Sleep(100);
            }
        }
    } else {
        result_text = L"The picture could not be prepared." NEXT;
        hopeless = 1;
    }
    sound_end();
    live_end();
    return 0;
}

// CarPlay runs as long as you like. Only a program without a sign of life is stuck.
static DWORD finish(HANDLE t) {
    u32 t0 = GetTickCount(), saved = 0;
    while (WaitForSingleObject(t, 1000)) {
        brake_good();
        if (quitting()) {
            live.leave = 1;
        }
        // the car is often switched off with the iPhone still plugged in: a new pairing must not get lost then
        if (installed && !saved && live.shown && age(draw.t_first) > 5000) {
            saved = 1;
            save();
        }
        if (age(live_beat ? live_beat : t0) > 60000) {
            return 1;
        }
    }
    return 0;
}

// Waits for an iPhone that had no session yet. 0 = the stick was away and is back: time to save
static int next_phone(void) {
    static u32 away;
    u32 i, t_switch = 0;
    for (i = 0;; ++i) {
        if (!status()) {
            rpt_s("the driver does not answer any more");
            rpt_nl();
            return 0;
        }
        if ((driver_status.state == CPL_S_READY || driver_status.state == CPL_S_CONFIG_FAILED) &&
            driver_status.session != plugged) {
            plugged = driver_status.session;
            if (plugged != by_us) {
                rounds = 0;
                declined = 0;
                t_plug = GetTickCount();
            }
            return 1;
        }
        // It was asked for the CarPlay mode, and comes back in it within a moment. If not, the driver asks again, and
        // after three times leaves the iPhone to the factory's program.
        if (driver_status.state != CPL_S_SWITCHING && driver_status.state != CPL_S_REFUSED) {
            t_switch = 0;
        } else if (!t_switch) {
            t_switch = GetTickCount() | 1;
        } else if (age(t_switch) > 5000) {
            t_switch = 0;
            plug_again("no CarPlay mode");
        }
        brake_good();
        if (quitting()) {
            return 0;
        }
        // at once, so that the report is complete before somebody puts the stick in or switches the car off
        if (i % 5 == 0 && installed && driver_notes()) {
            save();
        }
        if (i % 5 == 0 && !installed) {
            if (!on_stick(here)) {
                away = 1;
            } else if (away) {
                return 0;
            }
        }
        Sleep(200);
    }
}

static u32 since_start(void) {
    static u32 t0;
    if (!t0) {
        t0 = GetTickCount();
    }
    return GetTickCount() - t0;
}

// One session each time the iPhone is plugged in. 1 = ended by hand or stuck: then the last steps need a finger
static int sessions(void) {
    u32 n = 0, t_end = 0;
    HANDLE t;
    MEMORYSTATUS m;
    if (installed) {
        menu_wait();
    }
    if ((t = CreateThread(NULL, 65536, button_thread, NULL, 0x10000, NULL))) {
        CloseHandle(t);
    }
    while (next_phone()) {
        rpt_sec("Session");
        rpt_u(++n);
        rpt_s(", minute ");
        rpt_u(since_start() / 60000);
        memset(&m, 0, sizeof m);
        m.dwLength = sizeof m;
        GlobalMemoryStatus(&m);
        rpt_s(", free memory ");
        rpt_u(m.dwAvailPhys >> 10);
        rpt_s(" KB");
        // a loose plug or a phone that starts again by itself is back much sooner than a hand can do it
        if (t_end) {
            rpt_s(", ready again after ");
            rpt_u(age(t_end));
            rpt_s(" ms");
        }
        rpt_nl();
        air_fresh();
        memset(&offer_state, 0, sizeof offer_state);
        run_stage = carplay_offered = 0;
        bio_wait = 100;
        live_beat = 0;
        live.shown = live.leave = 0;
        result_text = L"The iPhone was not found.";
        // 0x10000: the size is the whole stack, not only its first part
        t = CreateThread(NULL, 256 * 1024, work, NULL, 0x10000, NULL);
        if (!t) {
            rpt_s("no thread");
            rpt_nl();
            result_text = L"Out of memory.";
            return 1;
        }
        if (finish(t)) {
            rpt_nl();
            rpt_s("STOPPED: the program got stuck");
            rpt_nl();
            result_text = L"The program got stuck.";
            sound_end();
            return 1;
        }
        CloseHandle(t);
        t_end = GetTickCount();
        if (hopeless) {
            return 1;
        }
        driver_notes();
        if (installed) {
            save();
            // kept apart: the next start of the unit writes a new report
            if (!live.shown && !live.leave) {
                store(home, FAILED, report_text, report_length);
            }
        }
        if (live.leave) {
            if (!installed) {
                sound_ask();
            }
            return 1;
        }
    }
    return 0;
}

// Which starting points for a version that stays exist on this unit? Only looks.
static void look(void) {
    static const WCHAR *const FACTORY_PROGRAMS[] = {L"\\Storage Card\\iTaskMgr.exe", L"\\Storage Card\\ATSA.exe",
                                                    L"\\Storage Card3\\DevHealth60.exe",
                                                    L"\\Storage Card\\System\\AppMain.exe"};
    u32 i;
    rpt_s("on the unit: iTaskMgr, ATSA, DevHealth60, AppMain =");
    for (i = 0; i < sizeof FACTORY_PROGRAMS / sizeof *FACTORY_PROGRAMS; ++i) {
        rpt_s(here(FACTORY_PROGRAMS[i]) ? " yes" : " no");
    }
    rpt_s(FindWindowW(MENU_CLASS, NULL) ? "; the factory menu runs" : "; the factory menu does not run");
    rpt_nl();
}

static int prepare(void) {
    static u8 rec[8 + 4 + sizeof phone_key];
    u8 a[8 + 32 + 4 + 128];
    u32 n, k = 0;
    // the ciphers that cpauth used with the real iPhone; ChaCha20 is new in this build and only meant for the session
    static const int SUITES[] = {
        MBEDTLS_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384, MBEDTLS_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
        MBEDTLS_TLS_ECDHE_RSA_WITH_AES_256_CBC_SHA384, MBEDTLS_TLS_ECDHE_RSA_WITH_AES_128_CBC_SHA256, 0};
    if (!identity(load(L"identity.bin", idfile, sizeof idfile))) {
        rpt_s("NOT TESTED: identity.bin is missing or damaged");
        rpt_nl();
        return 0;
    }
    n = load(L"pairing.bin", rec, sizeof rec);
    if (n > 12 && !memcmp(rec, "CPPR1\0\0\0", 8)) {
        memcpy(&phone_key_length, rec + 8, 4);
        if (phone_key_length != n - 12) {
            phone_key_length = 0;
        }
        memcpy(phone_key, rec + 12, phone_key_length);
    }
    mbedtls_memory_buffer_alloc_init(pool, sizeof pool);
    if (!crypto_start()) {
        return 0;
    }
    mbedtls_ssl_conf_ciphersuites(&tls_conf, SUITES);
    n = load(L"airplay.bin", a, sizeof a);
    if (n >= 76 && !memcmp(a, "CPAP1\0\0\0", 8)) {
        memcpy(&k, a + 40, 4);
        if (!k || k > 4 || n != 44 + 32 * k) {
            k = 0;
        }
    }
    if (k) {
        own_identity.phones = k;
        memcpy(own_identity.phone, a + 44, 32 * k);
        rpt_s("airplay.bin found");
        rpt_nl();
    }
    if (!air_start(k ? a + 8 : NULL)) {
        rpt_s("NOT TESTED: not enough memory");
        rpt_nl();
        return 0;
    }
    return 1;
}

void entry(HINSTANCE inst, HINSTANCE prev, LPCWSTR cmd, i32 show_cmd) {
    static WCHAR dll[MAX_PATH + 40];
    HANDLE h = NULL;
    u32 i, k;
    BOOL ok = FALSE, removed = TRUE;
    GetModuleFileNameW(NULL, home, MAX_PATH);
    home[MAX_PATH] = 0;
    quit_event = CreateEventW(NULL, TRUE, FALSE, QUIT);
    beside(home, L"", dll);
    for (k = 0; dll[k]; ++k) {
    }
    if (home[k] == 'U' && home[k + 1] == 'L') {
        installer(home);
        TerminateProcess(CE_CURPROC, 0);
    }
    if (home[k] == 'D' && home[k + 1] == 'e') {
        installed = 1;
        memcpy(home, HOME L"cplay.dll", sizeof HOME L"cplay.dll"); // any file that is there: only its folder counts
    }
    // one that got stuck starts the next one just before it ends
    for (i = 0; i < 25; ++i) {
        SetLastError(0);
        h = CreateEventW(NULL, FALSE, FALSE, RUNS);
        if (GetLastError() != 183) {
            break;
        }
        CloseHandle(h);
        // the installed one makes room; it comes back when the unit starts again
        if (!installed && !stopped()) {
            box(L"CarPlay is already running.");
            TerminateProcess(CE_CURPROC, 0);
        }
        Sleep(200);
    }
    h = NULL;
    if (installed && (i == 25 || !brake_free())) {
        TerminateProcess(CE_CURPROC, 0);
    }
    beside(home, L"cplay.dll", dll);
    // not a file: see keep()
    rpt_sec("Preparing");
    if (GetFileAttributesW(dll) == 0xFFFFFFFFu) {
        rpt_s("NOT TESTED: cplay.dll is not next to the program");
        rpt_nl();
        save();
        box(L"Not tested: cplay.dll is missing.");
        goto end;
    }
    if (!prepare()) {
        save();
        box(L"Not tested: identity.bin is missing or damaged, or the memory is full.");
        goto end;
    }
    if (!chip_open()) {
        save();
        box(L"Not tested: the Apple chip does not answer.");
        goto end;
    }
    look();
    // saved before the risky step: if the unit freezes, the report still says how far it got
    rpt_s("about to join the USB stack");
    rpt_nl();
    if (!save()) {
        box(L"Not tested: the report cannot be written to the stick.");
        goto end;
    }
    SetLastError(0);
    h = RegisterDevice(L"CPL", 1, dll, CPL_FULL);
    if (!h) {
        rpt_s("the driver did not start, error ");
        rpt_u(GetLastError());
        rpt_nl();
        save();
        box(L"The driver did not start. See the report.");
        goto end;
    }
    rpt_s("DRIVER LOADED");
    rpt_nl();
    driver = CreateFileW(L"CPL1:", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                         OPEN_EXISTING, 0, NULL);
    if (driver == INVALID_HANDLE_VALUE || !status()) {
        rpt_s("the driver does not answer, error ");
        rpt_u(GetLastError());
        rpt_nl();
    } else if (save()) {
        box(L"CarPlay is ready.\n\n1. Tap OK\n2. Take out the USB stick\n3. Unlock the iPhone and plug it in\n\nTo end the test: unplug the iPhone and put the stick back.");
        if (sessions()) {
            static WCHAR all[400];
            const WCHAR *p;
            for (k = 0, p = result_text; *p && k < 200;) {
                all[k++] = *p++;
            }
            for (p = HOW; *p;) {
                all[k++] = *p++;
            }
            while (camera_on()) {
                Sleep(200); // never a message in front of the camera
            }
            box(all);
            for (i = 0; i < 25 && status() && driver_status.state != CPL_S_GONE && driver_status.state != CPL_S_WAITING;
                 ++i) {
                Sleep(200);
            }
        }
    }
    if (driver != INVALID_HANDLE_VALUE) {
        driver_notes();
        CloseHandle(driver);
    }
    rpt_sec("Removing the driver");
    removed = DeregisterDevice(h);
    rpt_s(removed ? "removed" : "REMOVE FAILED");
    rpt_nl();
    for (k = 0, ok = FALSE; k < 3 && !ok; ++k) {
        for (i = 0; i < 30 && !(ok = save()); ++i) {
            Sleep(500);
        }
        if (!ok && k < 2) {
            box(L"The USB stick was not found, or it is full.\n\nPut it in, wait 10 seconds, then tap OK");
        }
    }
    if (!removed) {
        box(L"The driver could not be removed. Switch the car off and on again now.");
    }
    box(ok ? button_state.menu
                 ? L"Finished. The report is on the stick.\n\nNow switch the car off and on once, so that the menu is on its own again."
                 : L"Finished. The report is on the stick."
           : L"The report could not be saved. Write down the result you saw before.");
end:
    chip_close();
    // it got stuck, or the unit was not ready yet: a fresh one. The brake ends this after a few times.
    if (installed && removed && !quitting()) {
        Sleep(5000);
        start();
    }
    TerminateProcess(CE_CURPROC, 0);
}
