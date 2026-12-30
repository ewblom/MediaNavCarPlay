// The report: lines of text that a program collects in memory, for a unit without a console. The program saves them to
// a file itself: report_text and report_length. What no longer fits is left out.
//
// Copyright (c) 2026 ewblom. Licence: GPL-3.0, see the file LICENSE. Sources of others: THIRD_PARTY_NOTICES.md.

#ifndef REPORT_H
#define REPORT_H
#include "wince.h"

#ifndef REPORT_SIZE
#define REPORT_SIZE 65536
#endif

static char report_text[REPORT_SIZE];
static u32 report_length;

static void rpt_c(char c) {
    if (report_length < REPORT_SIZE) {
        report_text[report_length++] = c;
    }
}

static void rpt_s(const char *s) {
    while (*s) {
        rpt_c(*s++);
    }
}

// least: so many digits at least, with zeros in front
static void rpt_number(u32 n, u32 base, u32 least) {
    char digits[10];
    u32 i = 0;
    do {
        digits[i++] = "0123456789abcdef"[n % base];
        n /= base;
    } while (n || i < least);
    while (i) {
        rpt_c(digits[--i]);
    }
}

static void rpt_u(u32 n) {
    rpt_number(n, 10, 1);
}

static void rpt_x(u32 n) {
    rpt_s("0x");
    rpt_number(n, 16, 8);
}

static __attribute__((unused)) void rpt_b(const u8 *bytes, u32 n) {
    u32 i;
    for (i = 0; i < n; ++i) {
        rpt_number(bytes[i], 16, 2);
        rpt_c(' ');
    }
}

// ends the line
static void rpt_nl(void) {
    rpt_s("\r\n");
}

static void rpt_sec(const char *title) {
    rpt_nl();
    rpt_s("== ");
    rpt_s(title);
    rpt_nl();
}

#endif
