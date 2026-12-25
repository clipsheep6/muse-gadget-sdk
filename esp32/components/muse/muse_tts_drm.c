/*
 * Copyright (c) 2026 butter
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* Edge TTS DRM v2 token: port of edge_tts/drm.py (7.4.2). See muse_tts_drm.h.
 * All arithmetic is uint32_t, wrapping mod 2^32 like the reference's & mask. */

#include "muse_tts_drm.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TRUSTED_CLIENT_TOKEN "6A5AA1D4EAFF4E9FB37E23D68491D6F4"
#define WIN_EPOCH 11644473600ULL

/* Standard SHA-256 round constants. */
static const uint32_t K[64] = {
    0x428A2F98u, 0x71374491u, 0xB5C0FBCFu, 0xE9B5DBA5u, 0x3956C25Bu, 0x59F111F1u,
    0x923F82A4u, 0xAB1C5ED5u, 0xD807AA98u, 0x12835B01u, 0x243185BEu, 0x550C7DC3u,
    0x72BE5D74u, 0x80DEB1FEu, 0x9BDC06A7u, 0xC19BF174u, 0xE49B69C1u, 0xEFBE4786u,
    0x0FC19DC6u, 0x240CA1CCu, 0x2DE92C6Fu, 0x4A7484AAu, 0x5CB0A9DCu, 0x76F988DAu,
    0x983E5152u, 0xA831C66Du, 0xB00327C8u, 0xBF597FC7u, 0xC6E00BF3u, 0xD5A79147u,
    0x06CA6351u, 0x14292967u, 0x27B70A85u, 0x2E1B2138u, 0x4D2C6DFCu, 0x53380D13u,
    0x650A7354u, 0x766A0ABBu, 0x81C2C92Eu, 0x92722C85u, 0xA2BFE8A1u, 0xA81A664Bu,
    0xC24B8B70u, 0xC76C51A3u, 0xD192E819u, 0xD6990624u, 0xF40E3585u, 0x106AA070u,
    0x19A4C116u, 0x1E376C08u, 0x2748774Cu, 0x34B0BCB5u, 0x391C0CB3u, 0x4ED8AA4Au,
    0x5B9CCA4Fu, 0x682E6FF3u, 0x748F82EEu, 0x78A5636Fu, 0x84C87814u, 0x8CC70208u,
    0x90BEFFFAu, 0xA4506CEBu, 0xBEF9A3F7u, 0xC67178F2u,
};
/* Standard initial hash value. */
static const uint32_t IV[8] = {
    0x6A09E667u, 0xBB67AE85u, 0x3C6EF372u, 0xA54FF53Au, 0x510E527Fu, 0x9B05688Cu,
    0x1F83D9ABu, 0x5BE0CD19u,
};
/* Hardened first block: state after its leading zero-word rounds, the base
 * message schedule for words 16..29, and the constant adjustments. */
static const uint32_t ST[8] = {
    0xFD9FBEA2u, 0x91243CE7u, 0xBE499094u, 0xCD2E1E0Au, 0x6C006F49u, 0x04BD35ABu,
    0xFEB0A7E4u, 0x03EFFBD2u,
};
static const uint32_t SCHED[14] = {
    0xEB24BF9Eu, 0x1558691Fu, 0xA0C09EE2u, 0x0CFA32BAu, 0xA622EE8Cu, 0xD1DD9491u,
    0xC0DD25A0u, 0xF9E70AB6u, 0xF0C31573u, 0x7058CE4Eu, 0x7188E606u, 0x00E5AB33u,
    0xD258B060u, 0x72766564u,
};
#define SHA_ADJ 0xC9DC06A7u   /* replaces K[14] in the first block */
#define SIGMA0_ADJ 0x059C0B80u
#define SIGMA1_ADJ 0x000B92C0u

/* CS64: 14 coefficient/offset pairs and the rol16 multiply chain. */
static const uint32_t CS_COEF[14][2] = {
    {0xE82E91B1u, 0xB32700D0u}, {0x44DE24C6u, 0x88DFF51Du}, {0x3BEB65BCu, 0x29514038u},
    {0xC89C5933u, 0xB328CBDFu}, {0x8D1EC211u, 0xD405B4D5u}, {0x314EF5D5u, 0x26E55F3Cu},
    {0xE92491B1u, 0x607801C6u}, {0xF0A5B9D5u, 0x82B2C1FBu}, {0x06064CF3u, 0xFA51A3DAu},
    {0xDA79FA60u, 0x207CC464u}, {0xBED20560u, 0x3C3C74F3u}, {0x89F9C9F8u, 0xD2D14B61u},
    {0x35FA38C6u, 0xBB04A2C1u}, {0xCB49E3C6u, 0xC5626167u},
};
#define CS_FACTOR 0x82893933u
#define CS_ADJ0 0xF2F90B1Au
#define CS_ADJ1 0x0B1A0000u

static uint32_t rotr(uint32_t x, unsigned n) { return (x >> n) | (x << (32 - n)); }
static uint32_t rol16(uint32_t x) { return (x << 16) | (x >> 16); }
static uint32_t s0(uint32_t x) { return (x >> 7) ^ (x << 25) ^ (x >> 18) ^ (x << 14) ^ (x >> 3); }
static uint32_t s1(uint32_t x) { return (x >> 17) ^ (x << 15) ^ (x >> 19) ^ (x << 13) ^ (x >> 10); }

static uint32_t ld_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static uint32_t ld_le32(const uint8_t *p) {
    return ((uint32_t)p[3] << 24) | ((uint32_t)p[2] << 16) | ((uint32_t)p[1] << 8) | p[0];
}

/* Expand the schedule from word lo to 63 (standard small sigma). */
static void expand(uint32_t *w, int lo) {
    for (int i = lo; i < 64; i++) {
        w[i] = s1(w[i - 2]) + w[i - 7] + s0(w[i - 15]) + w[i - 16];
    }
}

/* Run SHA-256 rounds lo..63 over w, updating st in place. consts is K, or K
 * with index 14 replaced for the hardened first block. */
static void rounds(uint32_t *st, const uint32_t *w, int lo, const uint32_t *consts) {
    uint32_t a = st[0], b = st[1], c = st[2], d = st[3], e = st[4], f = st[5], g = st[6], h = st[7];
    for (int i = lo; i < 64; i++) {
        uint32_t t1 = h + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + (g ^ (e & (f ^ g))) + consts[i] + w[i];
        uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) | (c & (a | b)));
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    st[0] = a; st[1] = b; st[2] = c; st[3] = d; st[4] = e; st[5] = f; st[6] = g; st[7] = h;
}

/* The hardened SHA-256 of data (>= 7 bytes). The first block carries a 57-byte
 * zero prefix then data[:7]; its compression uses ST/SCHED and the adjustments.
 * Later blocks are standard. length field counts the 57-byte prefix. False on
 * allocation failure (out untouched). */
static bool drm_sha256(const uint8_t *data, size_t len, uint8_t out[32]) {
    uint32_t w[64];
    memset(w, 0, 14 * sizeof(uint32_t));
    w[14] = ((uint32_t)data[0] << 16) | ((uint32_t)data[1] << 8) | data[2];
    w[15] = ld_be32(data + 3);
    for (int i = 16; i < 30; i++) {
        uint32_t v = SCHED[i - 16];
        if (i - 2 >= 14) v += s1(w[i - 2]) ^ (i == 16 ? SIGMA1_ADJ : 0u);
        if (i - 7 >= 14) v += w[i - 7];
        if (i - 15 >= 14) v += s0(w[i - 15]) ^ (i == 29 ? SIGMA0_ADJ : 0u);
        w[i] = v;
    }
    w[30] = s1(w[28]) + w[23] + s0(w[15]) + w[14] + SHA_ADJ - K[14];
    expand(w, 31);

    uint32_t kb[64];
    memcpy(kb, K, sizeof kb);
    kb[14] = SHA_ADJ;
    uint32_t st[8];
    memcpy(st, ST, sizeof st);
    rounds(st, w, 14, kb);
    for (int i = 0; i < 8; i++) st[i] += IV[i];

    /* Remaining message: data[7:] + 0x80 + zeros + 64-bit big-endian bit length. */
    size_t n = len - 7;
    uint64_t length = 57 + len;
    int64_t rem = (55 - (int64_t)length) % 64;
    if (rem < 0) rem += 64;   /* C % can be negative */
    size_t zeros = (size_t)rem;
    size_t tail_len = n + 1 + zeros + 8;
    uint8_t *tail = malloc(tail_len);
    if (!tail) { return false; }
    memcpy(tail, data + 7, n);
    tail[n] = 0x80;
    memset(tail + n + 1, 0, zeros);
    uint64_t bits = length * 8;
    for (int i = 0; i < 8; i++) tail[n + 1 + zeros + i] = (uint8_t)(bits >> (56 - 8 * i));
    for (size_t off = 0; off < tail_len; off += 64) {
        for (int i = 0; i < 16; i++) w[i] = ld_be32(tail + off + 4 * i);
        expand(w, 16);
        uint32_t work[8];
        memcpy(work, st, sizeof work);
        rounds(work, w, 0, K);
        for (int i = 0; i < 8; i++) st[i] += work[i];
    }
    free(tail);
    for (int i = 0; i < 8; i++) {
        out[4 * i] = (uint8_t)(st[i] >> 24);
        out[4 * i + 1] = (uint8_t)(st[i] >> 16);
        out[4 * i + 2] = (uint8_t)(st[i] >> 8);
        out[4 * i + 3] = (uint8_t)st[i];
    }
    return true;
}

/* CS64 digest words over data, keyed by the first 8 bytes of its SHA digest.
 * False on allocation failure (out untouched). */
static bool cs64(const uint8_t *data, size_t len, const uint8_t digest[32], uint32_t out[2]) {
    uint32_t key_a = ld_le32(digest) | 1u;
    uint32_t key_b = ld_le32(digest + 4) | 1u;
    uint32_t factors[2] = { key_a * CS_FACTOR, key_b * CS_FACTOR };

    /* Words of (0x00 + data), little-endian, zero-padded to an even count. */
    size_t nwords = (len + 1 + 3) / 4;
    if (nwords % 2) nwords++;
    size_t total = 14 + nwords;
    uint32_t *terms = malloc(total * sizeof(uint32_t));
    uint32_t *offsets = malloc(total * sizeof(uint32_t));
    if (!terms || !offsets) { free(terms); free(offsets); return false; }
    for (int i = 0; i < 14; i++) {
        terms[i] = CS_COEF[i][0] * factors[i % 2];
        offsets[i] = CS_COEF[i][1];
    }
    for (size_t j = 0; j < nwords; j++) {
        uint8_t b[4] = {0, 0, 0, 0};
        for (int k = 0; k < 4; k++) {
            size_t idx = j * 4 + k;          /* idx 0 is the prepended zero */
            if (idx >= 1 && idx - 1 < len) b[k] = data[idx - 1];
        }
        uint32_t word = ld_le32(b);
        uint32_t term = word * (j % 2 == 0 ? key_a : key_b);
        uint32_t offset = rol16(word) * (j % 2 == 0 ? 0xEF0569FBu : 0xC31713DBu);
        if (j == 0) { term += CS_ADJ0 * factors[0]; offset += CS_ADJ1; }
        terms[14 + j] = term;
        offsets[14 + j] = offset;
    }

    uint32_t swap_acc = 0, swap_last = 0, state = 0, acc = 0;
    for (size_t i = 0; i < total; i += 2) {
        uint32_t x = terms[i], y = terms[i + 1];
        uint32_t t = rol16(offsets[i] + x);
        uint32_t q = t * 0x76F50F34u;
        swap_acc += rol16(q) * 0xC3EFEA97u + q;
        t = rol16(offsets[i + 1] + y);
        q = t * 0x1881CE3Cu;
        swap_last = rol16(q) * 0x35BD1EC9u + q;
        swap_acc += swap_last;

        state = state * key_a + x;
        state = rol16(state) * 0xCF98B111u;
        state = rol16(state) * 0x87085B9Fu;
        state = rol16(state) * 0x12CEB96Du;
        state = rol16(state) * 0x257E1D83u;
        acc += state;
        t = state * key_b + y;
        t = rol16(t) * 0xA27416F5u;
        t = rol16(t) * 0xD38396FFu;
        state = rol16(rol16(t) * 0x7C932B89u) * 0xBFA49F69u;
        acc += state;
    }
    free(terms);
    free(offsets);
    out[0] = swap_last ^ state;
    out[1] = swap_acc ^ acc;
    return true;
}

static void hex_upper(const uint8_t *bytes, size_t n, char *out) {
    static const char d[] = "0123456789ABCDEF";
    for (size_t i = 0; i < n; i++) {
        out[2 * i] = d[bytes[i] >> 4];
        out[2 * i + 1] = d[bytes[i] & 0xF];
    }
}

bool muse_tts_drm_token(uint64_t unix_s, char *out) {
    uint64_t ticks = unix_s + WIN_EPOCH;
    ticks -= ticks % 300;
    ticks *= 10000000ULL;
    char data[64];
    int n = snprintf(data, sizeof data, "%llu%s", (unsigned long long)ticks, TRUSTED_CLIENT_TOKEN);
    uint8_t digest[32];
    if (!drm_sha256((const uint8_t *)data, (size_t)n, digest)) {
        return false;
    }
    uint32_t cs[2];
    if (!cs64((const uint8_t *)data, (size_t)n, digest, cs)) {
        return false;
    }
    uint8_t cs_bytes[8];
    for (int i = 0; i < 4; i++) {
        cs_bytes[i] = (uint8_t)(cs[0] >> (8 * i));        /* little-endian */
        cs_bytes[4 + i] = (uint8_t)(cs[1] >> (8 * i));
    }
    hex_upper(cs_bytes, 8, out);          /* 16 hex */
    out[16] = '-';
    hex_upper(digest, 32, out + 17);      /* 64 hex */
    out[81] = '\0';
    return true;
}
