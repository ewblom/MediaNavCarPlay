// The microphone of the car, for calls and Siri.
//
// Part of cplive.c, after sound.c. The iPhone asks for it inside the request for sound stream 100: type "telephony" or
// "speechRecognition", and dataPort is where it wants the samples. The sound thread takes them from the wave driver
// into a ring, the network thread encrypts and sends them. waveIn device 0 is the microphone the factory uses for its
// own calls. In the wave driver (wavedev2_i2s.dll of this unit) input and output share one
// clock: a different rate for the second one is refused silently, and the samples then come at the wrong speed. So the
// microphone is opened with exactly the rate of the call. The report says how many samples a second really came.
// shortcut: a sound on stream 101 that already plays at another rate still causes that, convert the rate when the
// report shows it. At the start of each of its own calls the factory opens a mute for the microphone: MicomManager
// command 0x8A, 1 closes and 0 opens. We do that too. Then there are three ways, and the program tries the next one by
// itself while nothing but silence comes: the route of the factory for its voice control (command 0xCD), which also
// starts its echo canceller at 48000 Hz, so we take that rate too, unless our own sound already set the clock; the
// plain driver; both channels of the driver. In the car the first one gives sound and the other two only zeros. The
// report says which way gave sound, and that one stays.
//
// Based on EntryNav2-CarPlay, Copyright (c) 2026 Oğuz Karcan (GPL-3.0-or-later), and DiPlay, Copyright (c) DiPlay
// contributors (GPL-3.0); written anew in C and changed for this unit in 2026.
// Copyright (c) 2026 ewblom. Licence: GPL-3.0, see the file LICENSE. Sources of others: THIRD_PARTY_NOTICES.md.

#define MIC_BLOCKS  8
#define MIC_RING    16384u // samples, a power of 2
#define MIC_MOST    700u   // samples in one packet: it has to fit into one frame of the network
#define MIC_DEEP    1440u  // samples in one block of the driver
#define SILENT      8u     // a microphone that works is never this quiet for so long
#define SILENT_MS   1000u
#define MIC_MUTE    0x8Au
#define VOICE_ROUTE 0xCDu

// in this order: the voice route is the one that works in the car, the others give only zeros there
enum {
    WAY_ROUTE,
    WAY_PLAIN,
    WAY_STEREO,
    WAYS
};

// so long after a loud packet the voice of the other side may still be in the car
#define ECHO_MS 500u
static i16 mic_ring[MIC_RING], mic_mem[MIC_BLOCKS][MIC_DEEP];

// set by the network thread
static struct {
    volatile u32 gen, on, rate, n, rd;
    u32 port, call, seq, ts, sent, skipped, wanted;
    unsigned long long nonce;
    u8 key[32];
} mic_state;

// set by the sound thread
static struct {
    HANDLE in;
    WAVEHDR h[MIC_BLOCKS];
    volatile u32 wr;
    u32 gen, rate, n, gain, t_try, opens, errors, last_error, peak, raw, most_gain, quiet, frames, t_first, t_last, ms,
        counted, taken, step, loud, turns, route;
} mic;

// stays when the iPhone connects again
static struct {
    u32 way, tried[WAYS], loud[WAYS];
} mic_ways;

// ---- network thread -------------------------------------------------------------------------------------------------
static void mic_off(void) {
    if (mic_state.on) {
        mic_state.on = 0;
        ++mic_state.gen;
        SetEvent(sound.ev);
    }
}

// frames: as the iPhone wishes them, 0 = 20 ms, or 10 when that is too much for one packet
static int mic_want(u32 rate, u32 ch, u32 frames, u32 port, int call, const u8 *key) {
    u32 n = frames;
    mic_off();
    ++mic_state.wanted;
    if (ch != 1 || !port || port > 65535) {
        return 0;
    }
    if (n < rate / 200 || n > MIC_MOST) {
        n = rate / 50;
        if (n > MIC_MOST) {
            n = rate / 100;
        }
    }
    memcpy(mic_state.key, key, 32);
    mic_state.rate = rate;
    mic_state.n = n;
    mic_state.port = port;
    mic_state.call = (u32)call;
    mic_state.seq = mic_state.ts = 0;
    mic_state.nonce = 0;
    mic_state.rd = mic.wr;
    mic_state.on = 1;
    ++mic_state.gen;
    SetEvent(sound.ev);
    return 1;
}

static void mic_send(void) {
    static u8 p[12 + 2 * MIC_MOST + 16 + 8], b[2 * MIC_MOST];
    u8 nonce[12];
    u32 i, w, n = mic_state.n;
    // what stands in the ring still belongs to the one before
    if (!mic_state.on || mic.gen != mic_state.gen) {
        return;
    }
    w = mic.wr - mic_state.rd;
    // the network stood still: go on with the newest
    if (w > mic_state.rate / 4) {
        w -= mic_state.rate / 20;
        w -= w % n;
        mic_state.rd += w;
        mic_state.ts += w;
        mic_state.skipped += w;
    }
    while (mic.wr - mic_state.rd >= n) {
        for (i = 0; i < n; ++i) {
            i16 s = mic_ring[(mic_state.rd + i) % MIC_RING];
            b[2 * i] = (u8)(s >> 8);
            b[2 * i + 1] = (u8)s;
        }
        p[0] = 0x80;
        p[1] = 100;
        put16(p + 2, mic_state.seq & 0xFFFF);
        put32(p + 4, mic_state.ts);
        put32(p + 8, 0);
        count_nonce(mic_state.nonce, nonce);
        if (!seal(mic_state.key, nonce, p + 4, 8, b, 2 * n, p + 12)) {
            return;
        }
        memcpy(p + 28 + 2 * n, nonce + 4, 8);
        udp_send(airplay.peer_mac, airplay.peer_ip, PORT_SOUND, mic_state.port, p, 36 + 2 * n);
        ++mic_state.seq;
        ++mic_state.nonce;
        mic_state.ts += n;
        mic_state.rd += n;
        ++mic_state.sent;
    }
}

// ---- sound thread ---------------------------------------------------------------------------------------------------
static void mic_close(void) {
    u32 i;
    if (!mic.in) {
        return;
    }
    if (mic.counted) {
        mic.ms += mic.t_last - mic.t_first;
        mic.frames += mic.counted;
        mic.counted = 0;
    }
    waveInReset(mic.in);
    for (i = 0; i < MIC_BLOCKS; ++i) {
        if (mic.h[i].lpData) {
            waveInUnprepareHeader(mic.in, &mic.h[i], sizeof mic.h[i]);
            mic.h[i].lpData = NULL;
        }
    }
    waveInClose(mic.in);
    mic.in = NULL;
}

static void mic_route(u32 on) {
    if (mic.route == on) {
        return;
    }
    mic.route = on;
    micom(VOICE_ROUTE, on);
    Sleep(SWITCH_MS);
    if (!on && source_now() == SOURCE_USB) {
        speakers_to(SOURCE_USB);
    }
}

static void mic_end(void) {
    mic_close();
    mic_route(0);
}

static int mic_open(void) {
    WAVEFORMATEX f;
    u32 i, e, ch = mic_ways.way == WAY_STEREO ? 2 : 1, times;
    if (mic.t_try && age(mic.t_try) < 300) {
        return 0;
    }
    mic_route(mic_ways.way == WAY_ROUTE);
    mic.t_try = GetTickCount() | 1;
    mic.rate = mic_state.rate;
    // in a call the other side is heard at the rate of the call, and that sets the clock
    times = mic_ways.way == WAY_ROUTE && !mic_state.call && !voices[0].out && !voices[1].out && 48000 % mic.rate == 0
                ? 48000 / mic.rate
                : 1;
    mic.step = times * ch;
    mic.n = mic_state.n < MIC_DEEP / mic.step ? mic_state.n : MIC_DEEP / mic.step;
    memset(&f, 0, sizeof f);
    f.wFormatTag = 1;
    f.nChannels = (u16)ch;
    f.nSamplesPerSec = mic.rate * times;
    f.wBitsPerSample = 16;
    f.nBlockAlign = (u16)(2 * ch);
    f.nAvgBytesPerSec = f.nSamplesPerSec * f.nBlockAlign;
    if ((e = waveInOpen(&mic.in, 0, &f, (u32)sound.ev, 0, EVENT_CALLBACK))) {
        mic.in = NULL;
        ++mic.errors;
        mic.last_error = e;
        return 0;
    }
    for (i = 0; i < MIC_BLOCKS && !e; ++i) {
        WAVEHDR *h = &mic.h[i];
        memset(h, 0, sizeof *h);
        h->lpData = (char *)mic_mem[i];
        h->dwBufferLength = 2 * mic.n * mic.step;
        if (!(e = waveInPrepareHeader(mic.in, h, sizeof *h))) {
            e = waveInAddBuffer(mic.in, h, sizeof *h);
        } else {
            h->lpData = NULL;
        }
    }
    if (e || (e = waveInStart(mic.in))) {
        ++mic.errors;
        mic.last_error = e;
        mic_close();
        return 0;
    }
    ++mic.opens;
    mic.gain = 256;
    mic.taken = mic.loud = 0;
    ++mic_ways.tried[mic_ways.way];
    return 1;
}

// Makes a quiet voice louder, up to 8 times, and never lets a loud one clip. In a call the microphone goes down while
// the other side speaks, or they would hear themselves. shortcut: that is no real echo canceller, so both cannot speak
// at once; add one when that bothers in calls.
static void mic_take(i16 *s, u32 n) {
    u32 i, k, p = 0, w = mic.wr, quiet = mic_state.call && voices[0].t_loud && age(voices[0].t_loud) < ECHO_MS;
    i32 v;
    for (i = 0; i < n * mic.step; ++i) {
        u32 a = (u32)(s[i] < 0 ? -s[i] : s[i]);
        if (a > p) {
            p = a;
        }
    }
    if (p > mic.raw) {
        mic.raw = p;
    }
    if (p > mic.loud) {
        mic.loud = p;
    }
    if (p > mic_ways.loud[mic_ways.way]) {
        mic_ways.loud[mic_ways.way] = p;
    }
    // two channels or a higher rate: the average
    if (mic.step > 1) {
        for (i = 0; i < n; ++i) {
            for (v = 0, k = 0; k < mic.step; ++k) {
                v += s[i * mic.step + k];
            }
            s[i] = (i16)(v / (i32)mic.step);
        }
    }
    if (quiet) {
        ++mic.quiet;
    } else {
        while (mic.gain > 256 && mic.gain * p > 16000u * 256) {
            mic.gain -= mic.gain / 8;
        }
        if (p > 250 && mic.gain < 2048 && mic.gain * p < 10000u * 256) {
            mic.gain += mic.gain / 32;
        }
    }
    if (mic.gain > mic.most_gain) {
        mic.most_gain = mic.gain;
    }
    for (i = 0; i < n; ++i) {
        v = s[i] * (i32)mic.gain >> (quiet ? 11 : 8);
        v = v > 32767 ? 32767 : v < -32768 ? -32768 : v;
        mic_ring[w++ % MIC_RING] = (i16)v;
        if ((u32)(v < 0 ? -v : v) > mic.peak) {
            mic.peak = (u32)(v < 0 ? -v : v);
        }
    }
    mic.wr = w;
}

static int mic_run(void) {
    u32 i, gen = mic_state.gen;
    if (mic.gen != gen) {
        mic_close();
        mic.t_try = mic.turns = 0;
        // MicomManager leaves out a command that repeats the one before it
        if (!mic_state.on) {
            mic_route(0);
        } else {
            micom(MIC_MUTE, 1);
            micom(MIC_MUTE, 0);
            if (mic_open()) {
                mic_state.rd = mic.wr;
            }
        }
        mic.gen = gen;
        if (mic_state.gen != gen) {
            return 1; // the next stream began meanwhile: first the speaker, then the microphone
        }
    }
    if (!mic_state.on) {
        return 0;
    }
    if (!mic.in && !mic_open()) {
        return 1;
    }
    // they come back in the order they were given
    for (i = 0; i < MIC_BLOCKS; ++i) {
        WAVEHDR *h = &mic.h[mic.taken % MIC_BLOCKS];
        u32 e;
        if (!(h->dwFlags & WHDR_DONE)) {
            break;
        }
        mic.t_last = GetTickCount();
        if (!mic.taken++) {
            mic.t_first = mic.t_last;
        } else {
            mic.counted += h->dwBytesRecorded / 2 / mic.step;
        }
        mic_take((i16 *)h->lpData,
                 h->dwBytesRecorded / 2 / mic.step > mic.n ? mic.n : h->dwBytesRecorded / 2 / mic.step);
        waveInUnprepareHeader(mic.in, h, sizeof *h);
        h->dwFlags = 0;
        h->dwBytesRecorded = 0;
        if ((e = waveInPrepareHeader(mic.in, h, sizeof *h)) || (e = waveInAddBuffer(mic.in, h, sizeof *h))) {
            ++mic.errors;
            mic.last_error = e;
            mic_close();
            break;
        }
    }
    if (mic.in && mic.taken && mic.loud < SILENT && mic.turns < WAYS - 1 && age(mic.t_first) > SILENT_MS) {
        ++mic.turns;
        mic_close();
        mic_ways.way = (mic_ways.way + 1) % WAYS;
        mic.t_try = 0;
    }
    return 1;
}

static void mic_start(void) {
    memset(&mic_state, 0, sizeof mic_state);
    memset(&mic, 0, sizeof mic);
}

static void mic_report(void) {
    static const char *const MIC_WAY_NAMES[WAYS] = {"the factory's voice route", "plain", "both channels"};
    u32 i;
    if (!mic_state.wanted) {
        rpt_s("microphone: the iPhone did not ask for it");
        rpt_nl();
        return;
    }
    rpt_s("MICROPHONE: asked for ");
    rpt_u(mic_state.wanted);
    rpt_s(" times, opened ");
    rpt_u(mic.opens);
    rpt_s(", errors ");
    rpt_u(mic.errors);
    if (mic.errors) {
        rpt_s(" (last ");
        rpt_u(mic.last_error);
        rpt_s(")");
    }
    rpt_s("; last rate ");
    rpt_u(mic.rate);
    rpt_s(" Hz, the driver gave ");
    if (mic.ms) {
        rpt_u(mic.frames / mic.ms * 1000 + mic.frames % mic.ms * 1000 / mic.ms);
    } else {
        rpt_s("?");
    }
    rpt_s(" samples a second in ");
    rpt_u(mic.ms);
    rpt_s(" ms");
    rpt_nl();
    rpt_s("  packets sent ");
    rpt_u(mic_state.sent);
    rpt_s(", samples left out ");
    rpt_u(mic_state.skipped);
    rpt_s("; loudest from the driver ");
    rpt_u(mic.raw);
    rpt_s(" of 32767, sent ");
    rpt_u(mic.peak);
    rpt_s(", louder up to ");
    rpt_u(mic.most_gain * 10 / 256);
    rpt_s(" / 10, blocks made quiet against echo ");
    rpt_u(mic.quiet);
    rpt_nl();
    rpt_s("  ways to the microphone:");
    for (i = 0; i < WAYS; ++i) {
        if (mic_ways.tried[i]) {
            rpt_c(' ');
            rpt_s(MIC_WAY_NAMES[i]);
            rpt_s(" x ");
            rpt_u(mic_ways.tried[i]);
            rpt_s(" loudest ");
            rpt_u(mic_ways.loud[i]);
            rpt_c(';');
        }
    }
    rpt_s(mic_ways.loud[mic_ways.way] < SILENT ? " NONE GAVE SOUND" : " it works with: ");
    if (mic_ways.loud[mic_ways.way] >= SILENT) {
        rpt_s(MIC_WAY_NAMES[mic_ways.way]);
    }
    rpt_nl();
}
