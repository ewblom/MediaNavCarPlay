// cplay.h: what the USB driver cplay.dll (device name CPL1:) offers to programs.
//
// Copyright (c) 2026 ewblom. Licence: GPL-3.0, see the file LICENSE. Sources of others: THIRD_PARTY_NOTICES.md.

#pragma once

#include "wince.h"

#define CPL_VERSION 1
// RegisterDevice info: only look whether the driver can work on this unit, use nothing of it
#define CPL_CHECK_ONLY 0x43504C30u
#define CPL_TRIED      0x43504C32u // the same, and only if this version of USBware.dll was tried in a car
#define CPL_FULL       0x43504C31u // RegisterDevice info: wait for the iPhone
#define CPL_CODE(n)    ((0x22u << 16) | ((0x900u + (n)) << 2))
#define CPL_STATUS     CPL_CODE(0) // out: CplStatus
#define CPL_READ       CPL_CODE(1) // in: CplIo, out: at least CPL_BUF bytes. Returns one USB transfer
#define CPL_WRITE      CPL_CODE(2) // in: CplIo, out buffer: the bytes to send (0 to CPL_BUF)
// out: CplNotes. How the network was set up, and what the iPhone reported about it
#define CPL_NOTES CPL_CODE(3)
// Lets the iPhone go and takes it again, as if it had been plugged in once more: a new session number, a new set-up.
// Fails with 1167 without an iPhone
#define CPL_AGAIN CPL_CODE(4)
// out: what the driver noted since the last time, as text
#define CPL_TEXT     CPL_CODE(5)
#define CPL_TEXT_MAX 4096u
#define CPL_BUF      16384u
#define CPL_WAIT_MAX 10000u // longest wait of one read, in ms

// CPL_NCM_B is never opened any more: the iPhone's CarPlay network is the first one
enum {
    CPL_MUX,
    CPL_NCM_A,
    CPL_NCM_B,
    CPL_PIPES
};

enum {
    CPL_S_CHECKED = 1,
    CPL_S_WAITING,
    CPL_S_SWITCHING,
    CPL_S_REFUSED,
    CPL_S_CONFIG_FAILED,
    CPL_S_READY,
    CPL_S_GONE
};

// session: from CplStatus, changes with every plug-in
typedef struct {
    u32 session, pipe, wait_ms;
} CplIo;

typedef struct {
    u32 size, version, state, session;
    u32 last_error; // status of the USB stack, 0 = none
    u32 configs, config_index, switches;
    u32 pipes; // bit n set: pipe n is open

    struct {
        u32 in_max, out_max, out_divisor, out_remainder, out_align, control_if;
        u8 mac[6], has_interrupt, pad;
    } ncm[2];

    u32 rx_bytes[CPL_PIPES], tx_bytes[CPL_PIPES];
} CplStatus;

// Kept apart from CplStatus, so that programs built before it still work. set[]: status of each step of the set-up, 0 =
// done, CPL_SKIPPED = not needed
#define CPL_SKIPPED  0xFFFFFFFFu
#define CPL_NOTE_LOG 8

enum {
    CPL_SET_IDLE,
    CPL_SET_FORMAT,
    CPL_SET_SIZE,
    CPL_SET_ACTIVE,
    CPL_SET_FILTER,
    CPL_SET_LISTEN,
    CPL_SET_STEPS
};

typedef struct {
    u32 size, session, set[CPL_SET_STEPS], abilities, formats;
    // GetTickCount after the set-up; notices so far; why listening ended, 0 = still listening
    u32 ready_ms, count, end;

    // the first ones
    struct {
        u32 ms, len;
        u8 d[16];
    } log[CPL_NOTE_LOG];
} CplNotes;
