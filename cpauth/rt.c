// What the compiler and Mbed TLS expect from a C library. memcpy and memset come from Windows CE.
//
// Copyright (c) 2026 ewblom. Licence: GPL-3.0, see the file LICENSE. Sources of others: THIRD_PARTY_NOTICES.md.

#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#define KEEP __attribute__((used))

KEEP int memcmp(const void *a, const void *b, size_t n) {
    const unsigned char *x = a, *y = b;
    for (; n; --n, ++x, ++y) {
        if (*x != *y) {
            return *x - *y;
        }
    }
    return 0;
}

KEEP void *memmove(void *d, const void *s, size_t n) {
    unsigned char *x = d;
    const unsigned char *y = s;
    if (x < y) {
        while (n--) {
            *x++ = *y++;
        }
    } else {
        while (n--) {
            x[n] = y[n];
        }
    }
    return d;
}

KEEP size_t strlen(const char *s) {
    size_t n = 0;
    while (s[n]) {
        ++n;
    }
    return n;
}

KEEP int strcmp(const char *a, const char *b) {
    while (*a && *a == *b) {
        a++, b++;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

KEEP int strncmp(const char *a, const char *b, size_t n) {
    while (n && *a && *a == *b) {
        a++, b++, n--;
    }
    return n ? (unsigned char)*a - (unsigned char)*b : 0;
}

KEEP char *strncpy(char *d, const char *s, size_t n) {
    size_t i;
    for (i = 0; i < n && s[i]; ++i) {
        d[i] = s[i];
    }
    for (; i < n; ++i) {
        d[i] = 0;
    }
    return d;
}

KEEP char *strchr(const char *s, int c) {
    for (;; ++s) {
        if (*s == (char)c) {
            return (char *)s;
        }
        if (!*s) {
            return 0;
        }
    }
}

KEEP char *strstr(const char *s, const char *w) {
    size_t n = strlen(w);
    for (; *s; ++s) {
        if (!strncmp(s, w, n)) {
            return (char *)s;
        }
    }
    return n ? 0 : (char *)s;
}

// only used to print names, which cpauth never does
KEEP int snprintf(char *b, size_t n, const char *f, ...) {
    if (n) {
        *b = 0;
    }
    (void)f;
    return -1;
}

KEEP void *calloc(size_t a, size_t b) {
    (void)a;
    (void)b;
    return 0;
}

KEEP void free(void *p) {
    (void)p;
}

KEEP int printf(const char *f, ...) {
    (void)f;
    return -1;
}

KEEP int fprintf(FILE *o, const char *f, ...) {
    (void)o;
    (void)f;
    return -1;
}

void Sleep(unsigned);

// Mbed TLS found its memory damaged. cplive.c gives up after a while
KEEP void exit(int c) {
    (void)c;
    for (;;) {
        Sleep(1000);
    }
}

// 64-bit helpers. The words are split by hand, so that none of these calls itself.
typedef union {
    uint64_t v;

    struct {
        uint32_t lo, hi;
    } w;
} U64;

KEEP uint64_t __ashldi3(uint64_t a, int n) {
    U64 x = {a}, r;
    if (!n) {
        return a;
    }
    if (n >= 32) {
        r.w.lo = 0;
        r.w.hi = x.w.lo << (n - 32);
    } else {
        r.w.lo = x.w.lo << n;
        r.w.hi = x.w.hi << n | x.w.lo >> (32 - n);
    }
    return r.v;
}

KEEP uint64_t __lshrdi3(uint64_t a, int n) {
    U64 x = {a}, r;
    if (!n) {
        return a;
    }
    if (n >= 32) {
        r.w.hi = 0;
        r.w.lo = x.w.hi >> (n - 32);
    } else {
        r.w.hi = x.w.hi >> n;
        r.w.lo = x.w.lo >> n | x.w.hi << (32 - n);
    }
    return r.v;
}

KEEP int64_t __ashrdi3(int64_t a, int n) {
    U64 x = {(uint64_t)a}, r;
    if (!n) {
        return a;
    }
    if (n >= 32) {
        r.w.hi = (uint32_t)((int32_t)x.w.hi >> 31);
        r.w.lo = (uint32_t)((int32_t)x.w.hi >> (n - 32));
    } else {
        r.w.hi = (uint32_t)((int32_t)x.w.hi >> n);
        r.w.lo = x.w.lo >> n | x.w.hi << (32 - n);
    }
    return (int64_t)r.v;
}

static uint64_t divmod(uint64_t a, uint64_t b, uint64_t *rest) {
    U64 q, x = {a}, r;
    int i;
    q.v = 0;
    r.v = 0;
    for (i = 63; i >= 0; --i) {
        r.w.hi = r.w.hi << 1 | r.w.lo >> 31;
        r.w.lo = r.w.lo << 1 | ((i >= 32 ? x.w.hi >> (i - 32) : x.w.lo >> i) & 1);
        if (r.v >= b) {
            r.v -= b;
            if (i >= 32) {
                q.w.hi |= 1u << (i - 32);
            } else {
                q.w.lo |= 1u << i;
            }
        }
    }
    if (rest) {
        *rest = r.v;
    }
    return q.v;
}

KEEP uint64_t __udivdi3(uint64_t a, uint64_t b) {
    return divmod(a, b, 0);
}

KEEP uint64_t __umoddi3(uint64_t a, uint64_t b) {
    uint64_t r;
    divmod(a, b, &r);
    return r;
}
