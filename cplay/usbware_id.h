// The version of USBware.dll that the driver knows: place and size of its code, and a checksum of it. The driver
// compares them before it does anything, because it calls that code at fixed addresses. usbware.py shows these numbers
// for an NK.BIN.
//
// Copyright (c) 2026 ewblom. Licence: GPL-3.0, see the file LICENSE. Sources of others: THIRD_PARTY_NOTICES.md.

#define USBWARE_TEXT 0xC09B1000u
#define USBWARE_SIZE 0x42BFCu
#define USBWARE_HASH 0xC3FC0E98u

static u32 fingerprint(void) {
    const volatile u32 *p = (const volatile u32 *)USBWARE_TEXT;
    u32 n = USBWARE_SIZE / 4, h = 0x811C9DC5u;
    while (n--) {
        h = (h ^ *p++) * 0x01000193u;
    }
    return h;
}
