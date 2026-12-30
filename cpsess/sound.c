// The sound of CarPlay through the speakers of the car.
//
// Part of cplive.c. The iPhone sends plain samples (LPCM, 16 bits, high byte first) in encrypted UDP packets: stream
// 100 is music, speech and rings, stream 101 is short sounds and spoken directions. The network thread decrypts them
// into a ring per stream. The sound thread hands them to the wave driver, one waveOut per stream, and the driver mixes
// them. What the speakers play is chosen by a switch that the factory's MicomManager controls. While CarPlay plays we
// ask it for the source "USB", which is the sound of this processor, and afterwards for the source that was there
// before. If somebody chose another one meanwhile, that stays. Besides the switch there is a mute for everything this
// processor plays. The factory's AppMain opens it each time it starts USB, iPod or Bluetooth music, and closes it when
// that pauses (command 0x8B, 0 opens, 1 closes). Without it the radio goes silent and nothing takes its place. The
// microphone for calls and Siri is in mic.c; the sound thread serves it as well. The wave driver (wavedev2_i2s.dll)
// plays from two buffers of 4096 bytes in turn. At the start it fills both with what it was given so far, and after
// that one per interrupt. If the second one stays empty at the start, it never catches up: until the sound stops there
// is a tiny gap at every change of buffers, a crackle 40 times a second. So each block we give it is large enough for
// both: 2048 frames. Afterwards the program asks whether the sound was heard. If not, beeps along every way to the
// speakers show where it gets lost.
//
// Based on EntryNav2-CarPlay, Copyright (c) 2026 Oğuz Karcan (GPL-3.0-or-later), and DiPlay, Copyright (c) DiPlay
// contributors (GPL-3.0); written anew in C and changed for this unit in 2026.
// Copyright (c) 2026 ewblom. Licence: GPL-3.0, see the file LICENSE. Sources of others: THIRD_PARTY_NOTICES.md.

#define RING           262144u // 1.3 seconds of 48 kHz stereo
#define BLOCKS_OUT     3       // 2 below 32 kHz, where a block lasts longer
#define BLOCK          2048u   // frames: both buffers of the driver, see above
#define EVENT_CALLBACK 0x50000u
#define SOURCE_USB     2u
#define SOURCE_BT      5u
// MicomManager passes a new source on after 50 ms, and the factory waits 200 ms before it opens the mute
#define SWITCH_MS 250u
#define SOURCE_AT 0xAEC // in the shared memory of MicomManager
#define QUIET_MS  3000u // so long after the last sound the old source comes back

typedef struct {
    u8 on, first, ch, media;
    volatile u32 gen;
    u8 key[32];
    u32 rate, ts, prefill, low, high, level, blocks, queued;
    unsigned long long id;
    // bytes, they run on and on: only the network thread moves wr, only the sound thread rd
    volatile u32 wr, rd, t_in;
    volatile u32 t_loud; // when the last packet came that was more than silence
    // for the feedback: when the first sample was heard, and which one it was
    volatile u32 origin, first_ts, playing;
    u32 packets, lost, old, damaged, full;                                          // of the network thread
    u32 peak, starts, dry, t_dry, opens, errors, last_error, most, quicker, slower; // of the sound thread
    u32 tail, least, t_run, t_done, done, run_ms, run_n; // how fast the driver plays: a slow one has gaps
    HANDLE out;
    u32 have;
    WAVEHDR h[BLOCKS_OUT];
    u8 used[BLOCKS_OUT];
} Voice;

static Voice voices[2];
static u8 ring_mem[2][RING];
static u8 block_mem[2][BLOCKS_OUT][BLOCK * 4];

static struct {
    HANDLE t, ev, map;
    const volatile u8 *shm;
    volatile u32 stop, duck, again;
    u32 ducks, taken, keep, before, t_quiet, switches, failed, none, gain, t_duck, left, t_refused, first, open, opened,
        cpu;
} sound;

// ---- network thread -------------------------------------------------------------------------------------------------
static const struct {
    u32 bit, rate;
    u8 ch;
} FORMATS[] = {{0x4, 8000, 1},    {0x8, 8000, 2},    {0x10, 16000, 1},   {0x20, 16000, 2},
               {0x40, 24000, 1},  {0x80, 24000, 2},  {0x100, 32000, 1},  {0x200, 32000, 2},
               {0x400, 44100, 1}, {0x800, 44100, 2}, {0x4000, 48000, 1}, {0x8000, 48000, 2}};

static u32 sound_rate(u32 f) {
    u32 i;
    for (i = 0; i < sizeof FORMATS / sizeof *FORMATS; ++i) {
        if (FORMATS[i].bit == f) {
            return FORMATS[i].rate;
        }
    }
    return 0;
}

static u32 sound_channels(u32 f) {
    u32 i;
    for (i = 0; i < sizeof FORMATS / sizeof *FORMATS; ++i) {
        if (FORMATS[i].bit == f) {
            return FORMATS[i].ch;
        }
    }
    return 0;
}

// the speakers play CarPlay's music
static int sound_ours(void) {
    return voices[0].on && sound.shm && sound.shm[SOURCE_AT] == SOURCE_USB;
}

// they play the radio or something else of the car
static int sound_other(void) {
    return sound.shm && sound.shm[SOURCE_AT] != SOURCE_USB;
}

static void sound_again(void) {
    sound.again = 1;
    if (sound.ev) {
        SetEvent(sound.ev);
    }
}

static void mic_off(void);

static int sound_open(u32 type, u32 format, int media, unsigned long long id, const u8 *key) {
    Voice *v;
    u32 i, w;
    if (type != 100 && type != 101) {
        return 0;
    }
    for (i = 0; i < sizeof FORMATS / sizeof *FORMATS && FORMATS[i].bit != format; ++i) {
    }
    if (i == sizeof FORMATS / sizeof *FORMATS || !sound.t) {
        return 0;
    }
    if (type == 100) {
        mic_off();
    }
    v = &voices[type - 100];
    EnterCriticalSection(&queue.cs);
    // a pair of samples never crosses the end of the ring
    v->on = 1;
    v->first = 1;
    v->rate = FORMATS[i].rate;
    v->ch = FORMATS[i].ch;
    v->media = (u8)media;
    v->id = id;
    memcpy(v->key, key, 32);
    v->rd = v->wr = (v->wr + 3) & ~3u;
    v->playing = 0;
    i = v->rate / 1000 * 2 * v->ch;
    v->blocks = v->rate < 32000 ? 2 : BLOCKS_OUT;
    w = v->blocks * BLOCK * 2 * v->ch + 60 * i;
    v->prefill = (type == 100 ? 200 : 120) * i;
    if (v->prefill < w) {
        v->prefill = w;
    }
    v->t_in = GetTickCount();
    ++v->gen;
    LeaveCriticalSection(&queue.cs);
    SetEvent(sound.ev);
    // 0x41: this thread, the network. One step above the factory programs, or their work would make holes in the sound
    if (!sound.first) {
        sound.first = 1;
        CeSetThreadPriority((HANDLE)0x41, 250);
    }
    return 1;
}

static void sound_close(u32 type) {
    if (type != 100 && type != 101) {
        return;
    }
    if (type == 100) {
        mic_off();
    }
    EnterCriticalSection(&queue.cs);
    if (voices[type - 100].on) {
        voices[type - 100].on = 0;
        ++voices[type - 100].gen;
    }
    LeaveCriticalSection(&queue.cs);
    SetEvent(sound.ev);
}

static void sound_duck(int on) {
    sound.duck = (u32)on;
    if (on) {
        ++sound.ducks;
        sound.t_duck = GetTickCount();
    }
}

// swaps the bytes of each sample on the way
static void ring_put(Voice *v, const u8 *p, u32 n) {
    u8 *r = ring_mem[v - voices];
    u32 w = v->wr, i, most = 0;
    for (i = 0; i + 1 < n; i += 2, w += 2) {
        r[w % RING] = p[i + 1];
        r[w % RING + 1] = p[i];
    }
    v->wr = w;
    // one sample in 16 is enough to see how loud it is
    for (i = 0; i < n; i += 32) {
        w = p[i] & 0x80 ? (u32)(p[i] ^ 0xFF) : p[i];
        if (w > most) {
            most = w;
        }
    }
    if (most > v->peak) {
        v->peak = most;
    }
    if (most >= 3) {
        v->t_loud = GetTickCount() | 1;
    }
}

static void sound_in(u32 which, const u8 *p, u32 n) {
    Voice *v = &voices[which];
    static u8 plain[2048];
    u8 nonce[12], *r = ring_mem[which];
    u32 frame = 2u * v->ch, ts, gap, i, w;
    if (!v->on) {
        return;
    }
    if (n < 36 || n - 20 > sizeof plain) {
        ++v->damaged;
        return;
    }
    memset(nonce, 0, 4);
    memcpy(nonce + 4, p + n - 8, 8);
    if (!unseal(v->key, nonce, p + 4, 8, p + 12, n - 20, plain)) {
        ++v->damaged;
        return;
    }
    n = (n - 36) / frame * frame;
    ts = be32(p + 4);
    if (!v->first) {
        gap = ts - v->ts;
        if ((i32)gap < 0 && (i32)gap > -(i32)v->rate) {
            ++v->old;
            return;
        }
        // something got lost: the last sound once more in its place, that is less audible than silence
        if (gap && gap < v->rate / 4) {
            v->lost += gap;
            gap *= frame;
            if (gap + n <= RING - (v->wr - v->rd)) {
                for (w = v->wr, i = 0; i < gap; i += 2, w += 2) {
                    u32 from = (w - (gap < n ? n : gap)) % RING;
                    r[w % RING] = r[from];
                    r[w % RING + 1] = r[from + 1];
                }
                v->wr = w;
            }
        }
    } else {
        v->first = 0;
    }
    v->ts = ts + n / frame;
    ++v->packets;
    v->t_in = GetTickCount();
    if (n > RING - (v->wr - v->rd)) {
        ++v->full;
        return;
    }
    ring_put(v, plain, n);
    if (!v->playing) {
        SetEvent(sound.ev);
    }
}

static int sound_udp(u32 port, const u8 *p, u32 n) {
    if (port == PORT_SOUND || port == PORT_SOUND + 1) {
        sound_in(port - PORT_SOUND, p, n);
        return 1;
    }
    return port == PORT_SOUND_CTL || port == PORT_SOUND_CTL + 1;
}

// The iPhone asks every two seconds what is being heard now.
static int sound_feedback(void) {
    u32 i;
    i32 a = -1, d;
    unsigned long long t;
    for (i = 0; i < 2; ++i) {
        if (voices[i].on) {
            Voice *v = &voices[i];
            u32 e, now = GetTickCount();
            if (a < 0) {
                a = p_array(p_root(), "streams");
            }
            d = p_dict(a, NULL);
            p_int(d, "type", 100 + i);
            p_int(d, "sampleRate", v->rate);
            if (!v->playing) {
                continue;
            }
            e = now - v->origin;
            if ((i32)e < 0) {
                e = 0;
            }
            clock_now(&t);
            p_int(d, "streamConnectionID", v->id);
            p_int(d, "timestamp", t);
            p_int(d, "timestampRawNs", (unsigned long long)now * 1000000u);
            p_int(d, "sampleTime", v->first_ts + e / 1000 * v->rate + e % 1000 * v->rate / 1000);
        }
    }
    return a >= 0;
}

// ---- the switch of the speakers -------------------------------------------------------------------------------------
static u32 source_now(void) {
    return sound.shm ? sound.shm[SOURCE_AT] : 99;
}

// as AppMain does it: 21 is its number, 4 the length of the value
static int micom(u32 command, u32 value) {
    HWND h = FindWindowW(L"MGRMCM", NULL);
    DWORD r = 0;
    if (!h) {
        sound.none = 1;
        return 0;
    }
    if (SendMessageTimeout(h, 0x8064, command << 16 | 21u << 8 | 4u, (i32)value, 0, 2500, &r)) {
        return 1;
    }
    ++sound.failed;
    return 0;
}

static int media_mute(u32 on) {
    if (!micom(0x8B, on)) {
        return 0;
    }
    sound.open = !on;
    if (!on) {
        ++sound.opened;
    }
    return 1;
}

static int source_set(u32 to) {
    u32 i;
    ++sound.switches;
    if (!micom(100, to)) {
        return 0;
    }
    for (i = 0; i < 50 && source_now() != to; ++i) {
        Sleep(10);
    }
    return source_now() == to;
}

static void source_start(void) {
    sound.map = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, 4, 0, 0xB70, L"MgrMcmShm");
    if (!sound.map) {
        return;
    }
    // it did not exist: MicomManager does not run
    if (GetLastError() != 183) {
        CloseHandle(sound.map);
        sound.map = NULL;
        return;
    }
    sound.shm = MapViewOfFile(sound.map, 4, 0, 0, 0);
}

static void source_end(void) {
    if (sound.shm) {
        UnmapViewOfFile((const void *)sound.shm);
    }
    sound.shm = NULL;
    if (sound.map) {
        CloseHandle(sound.map);
    }
    sound.map = NULL;
}

// MicomManager leaves out a mute command that repeats the one before it. Closing first makes sure that the opening
// arrives.
static int speakers_to(u32 to) {
    if (!media_mute(1)) {
        return 0;
    }
    if (source_now() != to && !source_set(to)) {
        return 0;
    }
    Sleep(SWITCH_MS);
    return media_mute(0);
}

// music keeps the switch until CarPlay ends, a short sound gives it back at once
static void source_take(int media) {
    u32 i, s = source_now();
    if (media) {
        sound.keep = 1;
    }
    if (s > 9 || (sound.t_refused && age(sound.t_refused) < 30000)) {
        return;
    }
    // 3 is the factory's iPod source, the same position of the switch
    if (s == SOURCE_USB || s == 3) {
        if (!sound.open && !media_mute(0)) {
            sound.t_refused = GetTickCount();
        }
        return;
    }
    sound.before = s;
    i = (u32)speakers_to(SOURCE_USB);
    sound.taken = source_now() == SOURCE_USB;
    sound.t_refused = i ? 0 : GetTickCount();
}

static void source_back(void) {
    if (sound.taken && source_now() == SOURCE_USB) {
        media_mute(1);
        source_set(sound.before);
        // Bluetooth and the like are behind the same mute
        if (sound.before >= 5 && sound.before <= 8) {
            Sleep(SWITCH_MS);
            media_mute(0);
        }
    }
    sound.taken = sound.keep = 0;
}

#include "mic.c"

// ---- sound thread ---------------------------------------------------------------------------------------------------
static void run_end(Voice *v) {
    if (v->t_run && v->t_done != v->t_run) {
        v->run_ms += v->t_done - v->t_run;
        v->run_n += v->done;
    }
    v->t_run = 0;
}

static void voice_close(Voice *v) {
    u32 i;
    run_end(v);
    if (!v->out) {
        return;
    }
    waveOutReset(v->out);
    for (i = 0; i < BLOCKS_OUT; ++i) {
        if (v->used[i]) {
            waveOutUnprepareHeader(v->out, &v->h[i], sizeof v->h[i]);
            v->used[i] = 0;
        }
    }
    waveOutClose(v->out);
    v->out = NULL;
    v->playing = 0;
}

static int voice_open(Voice *v) {
    WAVEFORMATEX f;
    u32 e;
    memset(&f, 0, sizeof f);
    f.wFormatTag = 1;
    f.nChannels = v->ch;
    f.nSamplesPerSec = v->rate;
    f.wBitsPerSample = 16;
    f.nBlockAlign = (u16)(2 * v->ch);
    f.nAvgBytesPerSec = v->rate * f.nBlockAlign;
    ++v->opens;
    e = waveOutOpen(&v->out, WAVE_MAPPER, &f, (u32)sound.ev, 0, EVENT_CALLBACK);
    if (e) {
        v->out = NULL;
        ++v->errors;
        v->last_error = e;
        return 0;
    }
    return 1;
}

// Fills one block. The clocks of the iPhone and of the wave driver differ a little: with too much in the ring one frame
// in 128 is left out, with too little one is played twice. Nobody hears that, and it keeps the delay where it was. What
// counts is the average of the last blocks, because the packets come in bunches, and what still waits in the driver
// belongs to it.
static u32 fill(Voice *v, u8 *to, u32 frames) {
    const u8 *r = ring_mem[v - voices];
    u32 fr = 2u * v->ch, n = v->wr - v->rd + v->queued, rd = v->rd, i, k, step, mode;
    i32 g = (i32)sound.gain, want;
    i16 *o = (i16 *)to;
    v->level += ((i32)n - (i32)v->level) / 16;
    mode = v->level > v->high ? 1 : v->level < v->low ? 2 : 0;
    want = sound.duck && v == &voices[0] ? 64 : 256;
    step = 0;
    for (i = 0; i < frames && v->wr - rd >= fr; ++i) {
        const i16 *s = (const i16 *)(r + rd % RING);
        if (g != want && v == &voices[0] && !(i & 3)) {
            g += g < want ? 1 : -1;
        }
        if (v == &voices[0] && g != 256) {
            for (k = 0; k < v->ch; ++k) {
                *o++ = (i16)(s[k] * g >> 8);
            }
        } else {
            *o++ = s[0];
            if (v->ch == 2) {
                *o++ = s[1];
            }
        }
        if (++step == 128) {
            step = 0;
            if (mode == 1 && v->wr - rd >= 2 * fr) {
                rd += fr;
                ++v->quicker;
            }
            if (mode == 2) {
                ++v->slower;
                continue;
            }
        }
        rd += fr;
    }
    if (v == &voices[0]) {
        sound.gain = (u32)g;
    }
    v->rd = rd;
    return i;
}

static void voice_run(Voice *v) {
    u32 i, e, n, fr = 2u * v->ch, frames = BLOCK, waiting = 0;
    n = v->wr - v->rd;
    if (n > v->most) {
        v->most = n;
    }
    v->queued = 0;
    for (i = 0; i < v->blocks; ++i) {
        WAVEHDR *h = &v->h[i];
        if (v->used[i]) {
            if (!(h->dwFlags & WHDR_DONE)) {
                ++waiting;
                v->queued += h->dwBufferLength;
                continue;
            }
            waveOutUnprepareHeader(v->out, h, sizeof *h);
            v->used[i] = 0;
            e = GetTickCount() | 1;
            if (v->t_run) {
                v->done += h->dwBufferLength / fr;
            } else {
                v->t_run = e;
                v->done = 0;
            }
            v->t_done = e;
        }
    }
    if (n) {
        v->tail = 0;
    }
    if (v->playing && n && waiting < v->least) {
        v->least = waiting;
    }
    // ran dry: collect a reserve before going on
    if (v->playing && !waiting && (n || v->tail)) {
        v->playing = 0;
        v->t_dry = GetTickCount();
        run_end(v);
    }
    if (!v->playing) {
        if (n) {
            source_take(v->media); // takes a moment, meanwhile the reserve comes in
        }
        n = v->wr - v->rd;
        if (n < v->prefill && !(n && age(v->t_in) > 300)) {
            return; // a very short sound never fills it
        }
        if (n < 2 * fr) {
            return;
        }
        if (v->out == NULL && !voice_open(v)) {
            v->rd = v->wr;
            return;
        }
        // i: 40 ms
        i = 40 * (v->rate / 1000) * fr;
        v->low = v->prefill - BLOCK * fr;
        v->high = v->low + 2 * i;
        v->low -= i;
        // the switch took a while. Music goes on from now, but of a spoken direction nothing may be missing: then the
        // delay
        // stays
        if (n > v->prefill + i) {
            if (v->media) {
                v->rd = v->wr - v->prefill;
            } else {
                v->high += n - v->prefill;
            }
        }
        n = v->wr - v->rd;
        v->level = n - BLOCK * fr;
        ++v->starts;
        if (v->starts == 1) {
            v->least = v->blocks;
        }
        if (v->t_dry && age(v->t_dry) < 1500) {
            ++v->dry;
        }
    }
    for (i = 0; i < v->blocks; ++i) {
        WAVEHDR *h = &v->h[i];
        if (v->used[i]) {
            continue;
        }
        // there is still time to wait for a whole block
        if (v->playing && v->wr - v->rd < frames * fr && waiting > 1) {
            break;
        }
        n = fill(v, block_mem[v - voices][i], frames);
        // the end, or a pause: one block of silence, because the driver stops with its last buffer unplayed
        if (!n) {
            // nothing waits any more: at once, or the end would be lost
            if (v->tail || (waiting && age(v->t_in) < 60)) {
                break;
            }
            v->tail = 1;
            n = frames;
            memset(block_mem[v - voices][i], 0, n * fr);
        }
        memset(h, 0, sizeof *h);
        h->lpData = (char *)block_mem[v - voices][i];
        h->dwBufferLength = n * fr;
        if ((e = waveOutPrepareHeader(v->out, h, sizeof *h)) || (e = waveOutWrite(v->out, h, sizeof *h))) {
            ++v->errors;
            v->last_error = e;
            voice_close(v);
            return;
        }
        v->used[i] = 1;
        ++waiting;
        v->queued += n * fr;
        if (!v->playing) {
            v->origin = GetTickCount();
            v->first_ts = v->ts - (v->wr - v->rd) / fr - n;
            v->playing = 1;
        }
    }
}

// ---- after CarPlay: a question, and beeps along every way to the speakers until one is heard ------------------------
static const struct {
    u32 dev, source;
    const char *name;
} MIC_WAY_NAMES[] = {{WAVE_MAPPER, SOURCE_USB, "the way of CarPlay: standard output, source USB"},
                     {0, SOURCE_USB, "output 0, source USB"},
                     {1, SOURCE_USB, "output 1, source USB"},
                     {WAVE_MAPPER, SOURCE_BT, "standard output, source Bluetooth"},
                     {1, SOURCE_BT, "output 1, source Bluetooth"}};

// three beeps of 440 Hz. The ring of stream 100 is free by now
static u32 beeps(u32 dev) {
    static WAVEHDR h;
    WAVEFORMATEX f;
    HANDLE out;
    u32 i, t, at, e, n = 44100 * 21 / 20;
    i16 *o = (i16 *)ring_mem[0];
    i32 s;
    memset(&f, 0, sizeof f);
    f.wFormatTag = 1;
    f.nChannels = 2;
    f.nSamplesPerSec = 44100;
    f.wBitsPerSample = 16;
    f.nBlockAlign = 4;
    f.nAvgBytesPerSec = 176400;
    for (i = 0, at = 0; i < n; ++i, at += 440u * 65536u / 44100u) {
        // a triangle, softer than a square
        s = (i32)(at & 0xFFFF);
        s = s < 32768 ? s - 16384 : 49152 - s;
        o[2 * i] = o[2 * i + 1] = (i16)(i % 15435 < 8820 ? s * 8000 / 16384 : 0); // 200 ms on, 150 ms off
    }
    if ((e = waveOutOpen(&out, dev, &f, (u32)sound.ev, 0, EVENT_CALLBACK))) {
        return e;
    }
    memset(&h, 0, sizeof h);
    h.lpData = (char *)o;
    h.dwBufferLength = n * 4;
    t = GetTickCount();
    if (!(e = waveOutPrepareHeader(out, &h, sizeof h))) {
        if (!(e = waveOutWrite(out, &h, sizeof h))) {
            while (!(h.dwFlags & WHDR_DONE) && age(t) < 2500) {
                WaitForSingleObject(sound.ev, 20);
            }
        }
        if (!e && age(t) < 900) {
            e = 1000; // over before it can have been played
        }
        waveOutReset(out);
        waveOutUnprepareHeader(out, &h, sizeof h);
    }
    waveOutClose(out);
    return e;
}

static int camera_on(void);

static int yes(const WCHAR *s) {
    while (camera_on()) {
        Sleep(200);
    }
    return MessageBoxW(NULL, s, L"cplive", MB_YESNO | MB_TOPMOST | MB_SETFOREGROUND) == IDYES;
}

// On the main thread, when the sound thread has ended.
static void sound_ask(void) {
    u32 i, e, v, heard = 0, was;
    WAVEOUTCAPS c;
    if (!sound.ev || sound.t || !live.shown) {
        return;
    }
    rpt_sec("Question about the sound");
    if (yes(L"Did you hear the sound of CarPlay from the car's speakers?")) {
        rpt_s("HEARD: the sound of CarPlay came from the speakers");
        rpt_nl();
        return;
    }
    rpt_s("NOT HEARD: the sound of CarPlay did not come from the speakers");
    rpt_nl();
    source_start();
    was = source_now();
    rpt_s("outputs: ");
    rpt_u(waveOutGetNumDevs());
    // the standard one, 0 and 1
    for (i = 0; i < 3; ++i) {
        v = 0;
        memset(&c, 0, sizeof c);
        e = waveOutGetVolume(i - 1, &v);
        rpt_s(i ? i == 1 ? "; 0: " : "; 1: " : "; standard: ");
        if (e) {
            rpt_s("no volume, error ");
            rpt_u(e);
        } else {
            rpt_s("volume ");
            rpt_x(v);
        }
        if (!waveOutGetDevCaps(i - 1, &c, sizeof c)) {
            rpt_s(", formats ");
            rpt_x(c.dwFormats);
            rpt_s(", channels ");
            rpt_u(c.wChannels);
        }
    }
    rpt_nl();
    if (sound.shm) {
        rpt_s("volume of the unit, of 31: main ");
        rpt_u(sound.shm[SOURCE_AT + 2]);
        rpt_s(", others ");
        rpt_u(sound.shm[SOURCE_AT + 3]);
        rpt_s(" ");
        rpt_u(sound.shm[SOURCE_AT + 4]);
        rpt_s(" ");
        rpt_u(sound.shm[SOURCE_AT + 5]);
        rpt_nl();
    }
    if (sound.shm && was <= 9 &&
        yes(L"Then the car plays three beeps, up to five times, each time another way. After each one it asks whether you heard them.\n\nSet the volume as you normally have it for the radio. Start?")) {
        for (i = 0; i < sizeof MIC_WAY_NAMES / sizeof *MIC_WAY_NAMES && !heard; ++i) {
            e = speakers_to(MIC_WAY_NAMES[i].source) ? beeps(MIC_WAY_NAMES[i].dev) : 1001;
            rpt_s("way ");
            rpt_u(i + 1);
            rpt_s(", ");
            rpt_s(MIC_WAY_NAMES[i].name);
            rpt_s(": ");
            if (e) {
                rpt_s("not played, error ");
                rpt_u(e);
                rpt_nl();
                continue;
            }
            heard = (u32)yes(L"Did you hear three beeps just now?");
            rpt_s(heard ? "BEEPS HEARD" : "silent");
            rpt_nl();
        }
    }
    if (sound.shm && was <= 9 && source_now() != was) {
        media_mute(1);
        source_set(was);
    }
    rpt_s("speaker source afterwards ");
    rpt_u(source_now());
    rpt_nl();
    source_end();
}

static DWORD sound_run(void *x) {
    u32 gen[2] = {0, 0}, i, busy = 0;
    source_start();
    sound.gain = 256;
    while (!sound.stop) {
        WaitForSingleObject(sound.ev, busy ? 10 : 100);
        busy = 0;
        for (i = 0; i < 2; ++i) {
            Voice *v = &voices[i];
            u32 g = v->gen;
            if (g != gen[i]) {
                // the iPhone is done, but the last words are still waiting: play them first
                if (!v->on && !v->media && !sound.stop && (v->playing || v->wr != v->rd) && age(v->t_in) < 3000) {
                    voice_run(v);
                    busy = 1;
                    continue;
                }
                voice_close(v);
                gen[i] = g;
            }
            if (v->on && v->gen == g) {
                voice_run(v);
                busy |= v->playing || v->wr != v->rd;
            }
        }
        busy |= (u32)mic_run();
        // back on the screen, but the driver chose the radio meanwhile
        if (sound.again) {
            sound.again = 0;
            if (voices[0].playing) {
                source_take(voices[0].media);
            }
        }
        // in case the iPhone forgets to end it
        if (sound.duck && !voices[1].playing && age(sound.t_duck) > 20000) {
            sound.duck = 0;
        }
        if (busy) {
            sound.t_quiet = GetTickCount();
        } else if (sound.taken && !sound.keep && age(sound.t_quiet) > QUIET_MS) {
            source_back();
        }
    }
    for (i = 0; i < 2; ++i) {
        voice_close(&voices[i]);
    }
    mic_end();
    source_back();
    sound.left = source_now();
    if (!sound.shm) {
        sound.none = 1;
    }
    source_end();
    sound.cpu = thread_ms(CE_CURTHREAD);
    return 0;
}

static void sound_start(void) {
    memset(&sound, 0, sizeof sound);
    memset(voices, 0, sizeof voices);
    mic_start();
    sound.before = 99;
    sound.ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (sound.ev) {
        sound.t = CreateThread(NULL, 65536, sound_run, NULL, 0x10000, NULL);
    }
    // it must never run dry, and it needs very little time
    if (sound.t) {
        CeSetThreadPriority(sound.t, 248);
    } else {
        rpt_s("no thread for the sound");
        rpt_nl();
    }
}

// Also called when the network thread is stuck: the speakers must go back to the source that was there before.
static void sound_end(void) {
    sound.stop = 1;
    if (sound.t) {
        SetEvent(sound.ev);
        WaitForSingleObject(sound.t, 20000);
        CloseHandle(sound.t);
        sound.t = NULL;
    }
}

static void sound_report(void) {
    u32 i, ms;
    for (i = 0; i < 2; ++i) {
        const Voice *v = &voices[i];
        if (!v->gen) {
            continue;
        }
        ms = v->run_ms;
        rpt_s(i ? "sound 101 (short sounds, directions): " : "sound 100 (music, speech): ");
        rpt_u(v->rate);
        rpt_s(" Hz, channels ");
        rpt_u(v->ch);
        rpt_s(", packets ");
        rpt_u(v->packets);
        rpt_s(", lost samples ");
        rpt_u(v->lost);
        rpt_s(", old ");
        rpt_u(v->old);
        rpt_s(", damaged ");
        rpt_u(v->damaged);
        rpt_s(", no room ");
        rpt_u(v->full);
        rpt_nl();
        rpt_s("  started ");
        rpt_u(v->starts);
        rpt_s(" times, ran dry ");
        rpt_u(v->dry);
        rpt_s(", driver opened ");
        rpt_u(v->opens);
        rpt_s(", errors ");
        rpt_u(v->errors);
        if (v->errors) {
            rpt_s(" (last ");
            rpt_u(v->last_error);
            rpt_s(")");
        }
        rpt_s(", most waiting ");
        rpt_u(v->most / (2u * v->ch) * 10 / (v->rate / 100));
        rpt_s(" ms, samples left out ");
        rpt_u(v->quicker);
        rpt_s(", played twice ");
        rpt_u(v->slower);
        rpt_s(", loudest ");
        rpt_u(v->peak * 100 / 127);
        rpt_s(" of 100");
        rpt_nl();
        rpt_s("  blocks of ");
        rpt_u(BLOCK);
        rpt_s(", at least ");
        rpt_u(v->least);
        rpt_s(" waiting in the driver; it played ");
        if (ms) {
            rpt_u(v->run_n / ms * 1000 + v->run_n % ms * 1000 / ms);
        } else {
            rpt_s("?");
        }
        rpt_s(" samples a second in ");
        rpt_u(ms);
        rpt_s(" ms");
        rpt_nl();
    }
    if (!voices[0].gen && !voices[1].gen) {
        rpt_s("NO SOUND STREAM was opened by the iPhone");
        rpt_nl();
    }
    mic_report();
    rpt_s("processor time of the sound: ");
    rpt_u(sound.cpu);
    rpt_s(" ms");
    rpt_nl();
    rpt_s("speaker source: ");
    if (sound.none) {
        rpt_s("MicomManager not found, ");
    }
    rpt_s("before CarPlay ");
    rpt_u(sound.before);
    rpt_s(", now ");
    rpt_u(sound.left);
    rpt_s(", switched ");
    rpt_u(sound.switches);
    rpt_s(" times, failed ");
    rpt_u(sound.failed);
    rpt_s(", mute ");
    rpt_s(sound.opened ? "opened" : "NOT opened");
    rpt_s(", music made quieter ");
    rpt_u(sound.ducks);
    rpt_s(" times");
    rpt_nl();
}
