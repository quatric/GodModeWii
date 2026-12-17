/*
 * pd.dat decryption (AES-256-CBC). Key, IV and the device-ID substitution are those of
 * WiiLink24/set-personal-data (pd_data.h / pd_data.cpp). Self-contained, byte-wise AES (the file is
 * 16 KiB, read once).
 */
#include <string.h>

#include "pd.h"

static const uint8_t PD_KEY[32] = {
    0x88, 0x7C, 0x13, 0x5A, 0x85, 0x9D, 0x41, 0x00, 0xA1, 0x82, 0x32, 0x89, 0x4A, 0xC8, 0x25, 0x00,
    0x3B, 0xBB, 0x65, 0x00, 0x1F, 0xFF, 0x40, 0x00, 0x5C, 0x82, 0x1C, 0x30, 0x58, 0x9A, 0xD0, 0x00,
};
static const uint8_t PD_IV[16] = {
    0xB2, 0xB4, 0xC4, 0x5D, 0x27, 0xCD, 0x45, 0x9D, 0x86, 0x1A, 0xBA, 0x25, 0x00, 0x00, 0x00, 0x00,
};

void pd_keys(uint32_t id, uint8_t key[32], uint8_t iv[16])
{
    memcpy(key, PD_KEY, 32);
    memcpy(iv, PD_IV, 16);
    key[7] = id >> 24;
    key[15] = id >> 16;
    key[23] = id >> 8;
    key[31] = id;
    iv[12] = id >> 24;
    iv[13] = id >> 16;
    iv[14] = id >> 8;
    iv[15] = id;
}

static uint8_t sbox[256], isbox[256];
static int tables;

static uint8_t xt(uint8_t x)
{
    return (uint8_t)((x << 1) ^ ((x & 0x80) ? 0x1B : 0));
}

static uint8_t gmul(uint8_t a, uint8_t b)
{
    uint8_t r = 0;
    while (b) {
        if (b & 1) r ^= a;
        a = xt(a);
        b >>= 1;
    }
    return r;
}

static void make_tables(void)
{
    if (tables) return;
    uint8_t p = 1, q = 1;
    do {
        p = p ^ (uint8_t)(p << 1) ^ ((p & 0x80) ? 0x1B : 0); /* p *= 3 */
        q ^= q << 1;                                         /* q /= 3 */
        q ^= q << 2;
        q ^= q << 4;
        if (q & 0x80) q ^= 0x09;
        uint8_t x = q ^ (uint8_t)((q << 1) | (q >> 7)) ^ (uint8_t)((q << 2) | (q >> 6)) ^
                    (uint8_t)((q << 3) | (q >> 5)) ^ (uint8_t)((q << 4) | (q >> 4));
        sbox[p] = x ^ 0x63;
    } while (p != 1);
    sbox[0] = 0x63;
    for (int i = 0; i < 256; i++)
        isbox[sbox[i]] = (uint8_t)i;
    tables = 1;
}

/* 15 round keys of 16 bytes for a 256-bit key */
static void expand(const uint8_t key[32], uint8_t rk[240])
{
    memcpy(rk, key, 32);
    uint8_t rcon = 1;
    for (int i = 8; i < 60; i++) {
        uint8_t t[4];
        memcpy(t, rk + (i - 1) * 4, 4);
        if (i % 8 == 0) {
            uint8_t a = t[0];
            t[0] = sbox[t[1]] ^ rcon;
            t[1] = sbox[t[2]];
            t[2] = sbox[t[3]];
            t[3] = sbox[a];
            rcon = xt(rcon);
        } else if (i % 8 == 4) {
            for (int k = 0; k < 4; k++)
                t[k] = sbox[t[k]];
        }
        for (int k = 0; k < 4; k++)
            rk[i * 4 + k] = rk[(i - 8) * 4 + k] ^ t[k];
    }
}

static void decrypt_block(const uint8_t rk[240], const uint8_t in[16], uint8_t out[16])
{
    uint8_t s[16];
    for (int i = 0; i < 16; i++)
        s[i] = in[i] ^ rk[14 * 16 + i];
    for (int r = 13; r >= 0; r--) {
        /* InvShiftRows (state is column-major: s[col * 4 + row]) */
        uint8_t t[16];
        for (int c = 0; c < 4; c++)
            for (int w = 0; w < 4; w++)
                t[((c + w) & 3) * 4 + w] = s[c * 4 + w];
        for (int i = 0; i < 16; i++)
            s[i] = isbox[t[i]] ^ rk[r * 16 + i];
        if (r == 0) break;
        for (int c = 0; c < 4; c++) {
            uint8_t *x = s + c * 4, a0 = x[0], a1 = x[1], a2 = x[2], a3 = x[3];
            x[0] = gmul(a0, 14) ^ gmul(a1, 11) ^ gmul(a2, 13) ^ gmul(a3, 9);
            x[1] = gmul(a0, 9) ^ gmul(a1, 14) ^ gmul(a2, 11) ^ gmul(a3, 13);
            x[2] = gmul(a0, 13) ^ gmul(a1, 9) ^ gmul(a2, 14) ^ gmul(a3, 11);
            x[3] = gmul(a0, 11) ^ gmul(a1, 13) ^ gmul(a2, 9) ^ gmul(a3, 14);
        }
    }
    memcpy(out, s, 16);
}

void pd_aes256_cbc_decrypt(const uint8_t key[32], const uint8_t iv[16], uint8_t *buf, size_t len)
{
    make_tables();
    uint8_t rk[240];
    expand(key, rk);
    /* back to front, so each block's previous ciphertext block is still there */
    for (size_t o = len & ~(size_t)15; o >= 16; o -= 16) {
        uint8_t p[16];
        decrypt_block(rk, buf + o - 16, p);
        const uint8_t *prev = o == 16 ? iv : buf + o - 32;
        for (int i = 0; i < 16; i++)
            buf[o - 16 + i] = p[i] ^ prev[i];
    }
}

int pd_decrypt(uint8_t *buf, uint32_t id)
{
    uint8_t key[32], iv[16];
    pd_keys(id, key, iv);
    pd_aes256_cbc_decrypt(key, iv, buf, PD_FILE_LENGTH);
    return !memcmp(buf, "PDFF\x02", 5);
}
