/* SPDX-License-Identifier: GPL-3.0-or-later */
/* netip_crypt.c — NETIP's encryption, the device's side (netip_crypt.h). */
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include <mbedtls/aes.h>
#include <mbedtls/base64.h>
#include <mbedtls/rsa.h>
#include <mbedtls/version.h>

#include "netip_crypt.h"
#include "secret.h"
#include "vg_random.h"

#define RSA_BYTES (NETIP_RSA_BITS / 8)
#define RSA_EXP   65537

static pthread_mutex_t     g_lock = PTHREAD_MUTEX_INITIALIZER;
static mbedtls_rsa_context g_rsa;       /* under g_lock: an operation with it changes its blinding */
static int                 g_have;

static void rsa_init(mbedtls_rsa_context *r)
{
#if MBEDTLS_VERSION_MAJOR >= 3
    mbedtls_rsa_init(r);
#else
    mbedtls_rsa_init(r, MBEDTLS_RSA_PKCS_V15, 0);
#endif
}

static int rng(void *ctx, unsigned char *out, size_t n)
{
    (void)ctx;
    return vg_random(out, n, VG_RAND_STRONG) == 0 ? 0 : MBEDTLS_ERR_RSA_RNG_FAILED;
}

/* As rng, waiting for the kernel's pool: vigild starts before it is ready. */
static int rng_wait(void *ctx, unsigned char *out, size_t n)
{
    int (*const *stop)(void) = ctx;
    for (;;) {
        if (*stop && (*stop)()) return MBEDTLS_ERR_RSA_RNG_FAILED;
        if (vg_random_wait(out, n, 500) == 0) return 0;
        if (errno != EAGAIN) return MBEDTLS_ERR_RSA_RNG_FAILED;
    }
}

int netip_rsa_make(int (*stop)(void))
{
    pthread_mutex_lock(&g_lock);
    int have = g_have;
    pthread_mutex_unlock(&g_lock);
    if (have) return 0;
    mbedtls_rsa_context r;
    rsa_init(&r);
    if (mbedtls_rsa_gen_key(&r, rng_wait, &stop, NETIP_RSA_BITS, RSA_EXP) != 0) {
        mbedtls_rsa_free(&r);
        return -1;
    }
    pthread_mutex_lock(&g_lock);
    int rc = 0;
    if (!g_have) {
        rsa_init(&g_rsa);
        rc = mbedtls_rsa_copy(&g_rsa, &r) == 0 ? 0 : -1;
        if (rc < 0) mbedtls_rsa_free(&g_rsa);
        g_have = rc == 0;
    }
    pthread_mutex_unlock(&g_lock);
    mbedtls_rsa_free(&r);
    return rc;
}

int netip_rsa_public(char *out, size_t cap)
{
    static const char dig[] = "0123456789ABCDEF";
    static const char exp[] = ",010001";                /* RSA_EXP, as XM's devices write it */
    unsigned char n[RSA_BYTES];
    if (cap < NETIP_RSA_HEX + sizeof exp) return -1;
    pthread_mutex_lock(&g_lock);
    int ok = g_have && mbedtls_rsa_export_raw(&g_rsa, n, sizeof n, NULL, 0, NULL, 0, NULL, 0, NULL, 0) == 0;
    pthread_mutex_unlock(&g_lock);
    if (!ok) return -1;
    for (int i = 0; i < RSA_BYTES; ++i) {
        out[2 * i] = dig[n[i] >> 4];
        out[2 * i + 1] = dig[n[i] & 15];
    }
    memcpy(out + NETIP_RSA_HEX, exp, sizeof exp);
    return 0;
}

static int hexval(int c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

int netip_rsa_open(const char *hex, char *out, size_t cap)
{
    unsigned char in[RSA_BYTES], text[RSA_BYTES];
    if (!cap) return -1;
    out[0] = 0;
    if (strlen(hex) != NETIP_RSA_HEX) return -1;
    for (int i = 0; i < RSA_BYTES; ++i) {
        int hi = hexval((unsigned char)hex[2 * i]), lo = hexval((unsigned char)hex[2 * i + 1]);
        if (hi < 0 || lo < 0) return -1;
        in[i] = (unsigned char)(hi << 4 | lo);
    }
    size_t n = 0;
    int rc = -1;
    pthread_mutex_lock(&g_lock);
    if (g_have) {
#if MBEDTLS_VERSION_MAJOR >= 3
        rc = mbedtls_rsa_pkcs1_decrypt(&g_rsa, rng, NULL, &n, in, text, sizeof text);
#else
        rc = mbedtls_rsa_pkcs1_decrypt(&g_rsa, rng, NULL, MBEDTLS_RSA_PRIVATE, &n, in, text, sizeof text);
#endif
    }
    pthread_mutex_unlock(&g_lock);
    int len = -1;
    if (rc == 0 && n < cap && !memchr(text, 0, n)) {
        memcpy(out, text, n);
        out[n] = 0;
        len = (int)n;
    }
    secret_wipe(text, sizeof text);
    return len;
}

/* An XM camera's list: the logins and the key exchange, and what carries
 * media (live, playback, download, talk, upgrades, AI pictures); and 2064,
 * the licence plates' pictures, which vigil sends clear as the other ones. */
static const uint16_t k_clear[] = {
    1000, 1001, 1008, 1009, 1010, 1011, 1050, 1054, 1412, 1413, 1414, 1422, 1424, 1425, 1426, 1432,
    1433, 1434, 1435, 1449, 1522, 1572, 1576, 1580, 1582, 1645, 2062, 2063, 2064, 2123, 2140, 3016, 3502,
};

const uint16_t *netip_clear_ids(size_t *n)
{
    *n = sizeof k_clear / sizeof *k_clear;
    return k_clear;
}

int netip_is_clear(int msgid)
{
    for (size_t i = 0; i < sizeof k_clear / sizeof *k_clear; ++i)
        if (k_clear[i] == msgid) return 1;
    return 0;
}

/* CBC with an IV of zeros, out of single blocks: OpenIPC's mbedTLS leaves
 * its own CBC out of the images without Wi-Fi. */
static int cbc(const uint8_t key[NETIP_AES_KEY], int mode, uint8_t *buf, size_t len)
{
    uint8_t prev[16] = { 0 }, in[16];
    mbedtls_aes_context a;
    mbedtls_aes_init(&a);
    int rc = mode == MBEDTLS_AES_ENCRYPT ? mbedtls_aes_setkey_enc(&a, key, 8 * NETIP_AES_KEY)
                                         : mbedtls_aes_setkey_dec(&a, key, 8 * NETIP_AES_KEY);
    for (size_t at = 0; at < len && rc == 0; at += 16) {
        uint8_t *b = buf + at;
        if (mode == MBEDTLS_AES_ENCRYPT) {
            for (int i = 0; i < 16; ++i) b[i] ^= prev[i];
            rc = mbedtls_aes_crypt_ecb(&a, mode, b, b);
            memcpy(prev, b, 16);
        } else {
            memcpy(in, b, 16);
            rc = mbedtls_aes_crypt_ecb(&a, mode, b, b);
            for (int i = 0; i < 16; ++i) b[i] ^= prev[i];
            memcpy(prev, in, 16);
        }
    }
    mbedtls_aes_free(&a);
    return rc;
}

char *netip_body_seal(const uint8_t key[NETIP_AES_KEY], const void *in, size_t len, size_t *out_len)
{
    if (len > SIZE_MAX / 2 - 64) return NULL;
    size_t n = (len & ~(size_t)15) + 16, cap = (n + 2) / 3 * 4 + 1, got = 0;    /* always padded, as XM's */
    uint8_t *buf = calloc(1, n);
    char *text = malloc(cap);
    if (buf && text) {
        memcpy(buf, in, len);
        if (cbc(key, MBEDTLS_AES_ENCRYPT, buf, n) != 0 ||
            mbedtls_base64_encode((unsigned char *)text, cap, &got, buf, n) != 0) got = 0;
    }
    free(buf);
    if (!got) {
        free(text);
        return NULL;
    }
    *out_len = got + 1;
    return text;
}

uint8_t *netip_body_open(const uint8_t key[NETIP_AES_KEY], const void *in, size_t len, size_t *out_len)
{
    const unsigned char *p = in;
    while (len && (p[len - 1] == 0 || p[len - 1] == '\n')) --len;
    size_t cap = len / 4 * 3 + 4, n = 0;
    uint8_t *buf = malloc(cap);
    if (!buf) return NULL;
    if (mbedtls_base64_decode(buf, cap - 1, &n, p, len) != 0 || !n || n % 16 ||
        cbc(key, MBEDTLS_AES_DECRYPT, buf, n) != 0) {
        free(buf);
        return NULL;
    }
    buf[n] = 0;
    *out_len = n;
    return buf;
}
