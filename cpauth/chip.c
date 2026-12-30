// Apple authentication chip on I2C1:, address 0x11, built into the unit by the factory.
//
// Part of cplive.c. Written registers: 0x20 (challenge length), 0x21 (challenge), 0x10 (start). The private key never
// leaves the chip.
//
// Copyright (c) 2026 ewblom. Licence: GPL-3.0, see the file LICENSE. Sources of others: THIRD_PARTY_NOTICES.md.

typedef struct {
    u8 slave, reg, pad[2];
    u8 *buf;
    u32 len;
} I2cReq;

#define I2C_READ_CODE  1
#define I2C_WRITE_CODE 2
#define CHALLENGE_LEN  20
static HANDLE i2c_bus = INVALID_HANDLE_VALUE;
static u8 cert[2048], signature[128];
static u32 cert_length;

static int xfer(DWORD code, u8 reg, u8 *buf, u32 n) {
    I2cReq r;
    DWORD got = 0;
    r.slave = 0x11;
    r.reg = reg;
    r.pad[0] = r.pad[1] = 0;
    r.buf = buf;
    r.len = n;
    if (code == I2C_WRITE_CODE) {
        return DeviceIoControl(i2c_bus, code, &r, sizeof r, NULL, 0, &got, NULL);
    }
    return DeviceIoControl(i2c_bus, code, NULL, 0, &r, sizeof r, &got, NULL);
}

// The chip refuses the bus while it sleeps or works, so every transfer is repeated for a while.
static int again(DWORD code, u8 reg, u8 *buf, u32 n) {
    u32 i;
    for (i = 0; i < 100; ++i) {
        if (xfer(code, reg, buf, n)) {
            return 1;
        }
        Sleep(2);
    }
    return 0;
}

static int chip_say(const char *s) {
    rpt_s("chip: ");
    rpt_s(s);
    rpt_nl();
    return 0;
}

static int chip_open(void) {
    u8 major = 0, len[2] = {0, 0};
    i2c_bus = CreateFileW(L"I2C1:", 0, 0, NULL, OPEN_EXISTING, 0x80, NULL);
    if (i2c_bus == INVALID_HANDLE_VALUE) {
        return chip_say("I2C1: cannot be opened");
    }
    if (!again(I2C_READ_CODE, 0x02, &major, 1)) {
        return chip_say("no answer");
    }
    if (major != 2) {
        return chip_say("not a 2.x chip");
    }
    if (!again(I2C_READ_CODE, 0x30, len, 2)) {
        return chip_say("no certificate length");
    }
    cert_length = be16(len);
    if (cert_length < 64 || cert_length > sizeof cert) {
        return chip_say("certificate length out of range");
    }
    if (!again(I2C_READ_CODE, 0x31, cert, cert_length) || cert[0] != 0x30) {
        return chip_say("certificate not readable");
    }
    rpt_s("chip: protocol 2, certificate ");
    rpt_u(cert_length);
    rpt_s(" bytes");
    rpt_nl();
    return 1;
}

// Signs the challenge of the iPhone. Returns the length of the signature, 0 = failed
static u32 chip_sign(u8 *challenge) {
    u8 len[2] = {0, CHALLENGE_LEN}, one = 1, st = 0;
    u32 t0, n, i, any = 0;
    if (!again(I2C_WRITE_CODE, 0x20, len, 2) || !again(I2C_WRITE_CODE, 0x21, challenge, CHALLENGE_LEN) ||
        !again(I2C_WRITE_CODE, 0x10, &one, 1)) {
        return (u32)chip_say("a write was not accepted");
    }
    for (t0 = GetTickCount(); GetTickCount() - t0 < 5000; Sleep(10)) {
        if (xfer(I2C_READ_CODE, 0x10, &st, 1) && (st & 0xf0)) {
            break;
        }
    }
    if (st & 0x80) {
        return (u32)chip_say("reports an error");
    }
    if (!(st & 0xf0)) {
        return (u32)chip_say("did not finish");
    }
    if (!again(I2C_READ_CODE, 0x11, len, 2)) {
        return (u32)chip_say("no signature length");
    }
    n = be16(len);
    if (!n || n > sizeof signature || !again(I2C_READ_CODE, 0x12, signature, n)) {
        return (u32)chip_say("no signature");
    }
    for (i = 0; i < n; ++i) {
        any |= signature[i];
    }
    if (!any) {
        return (u32)chip_say("the signature is empty");
    }
    rpt_s("chip: signed in ");
    rpt_u(GetTickCount() - t0);
    rpt_s(" ms, ");
    rpt_u(n);
    rpt_s(" bytes");
    rpt_nl();
    return n;
}

static void chip_close(void) {
    if (i2c_bus != INVALID_HANDLE_VALUE) {
        CloseHandle(i2c_bus);
    }
    i2c_bus = INVALID_HANDLE_VALUE;
}
