/* SPDX-License-Identifier: GPL-3.0-or-later */
/* secret.c — the credential store's cipher (see secret.h). */
#define _DEFAULT_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#include <mbedtls/base64.h>
#include <mbedtls/gcm.h>
#include <mbedtls/md.h>
#include <mbedtls/pkcs5.h>
#include <mbedtls/version.h>

#include "config.h"
#include "log.h"
#include "secret.h"
#include "vg_random.h"

#define NONCE_LEN 12
#define TAG_LEN   16
#define PLAIN_MAX 1024                  /* the longest value sealed (a camera URL's password) */

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static char            g_path[256];     /* "": the default */
static unsigned char   g_key[SECRET_KEY_LEN];
static int             g_have;          /* g_key holds the key */
static secret_rc_t     g_why = SECRET_OK; /* why not, once logged (not logged again) */

void secret_wipe(void *p, size_t n)
{
    volatile unsigned char *w = p;
    while (n--) *w++ = 0;
}

static void default_path(char *out, size_t cap)
{
    char dir[256];
    snprintf(dir, sizeof dir, "%s", config_path());
    snprintf(out, cap, "%s/%s", dirname(dir), SECRET_FILE);
}

static void path_locked(char *out, size_t cap)
{
    if (g_path[0]) snprintf(out, cap, "%s", g_path);
    else default_path(out, cap);
}

void secret_set_key_path(const char *path)
{
    pthread_mutex_lock(&g_lock);
    snprintf(g_path, sizeof g_path, "%s", path ? path : "");
    secret_wipe(g_key, sizeof g_key);
    g_have = 0;
    g_why = SECRET_OK;
    pthread_mutex_unlock(&g_lock);
}

const char *secret_key_path(char *out, size_t cap)
{
    pthread_mutex_lock(&g_lock);
    path_locked(out, cap);
    pthread_mutex_unlock(&g_lock);
    return out;
}

static int hexval(int c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* The key file is 64 hex digits and a newline: readable with cat, and a
 * truncated or edited one is told apart from a key. */
static secret_rc_t read_key(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT ? SECRET_ENOKEY : SECRET_EBADKEY;
    char text[2 * SECRET_KEY_LEN + 4];
    ssize_t n = read(fd, text, sizeof text);
    struct stat st;
    int mode_ok = fstat(fd, &st) == 0 && !(st.st_mode & 077);
    /* Ours but readable by others (a restore, a copy with cp): made 0600
     * again rather than refused, which would lose every password. */
    if (!mode_ok && st.st_uid == geteuid() && fchmod(fd, 0600) == 0) {
        vg_log("%s: was readable by others than its owner; made 0600", path);
        mode_ok = 1;
    }
    close(fd);
    secret_rc_t rc = SECRET_EBADKEY;
    if (n >= 2 * SECRET_KEY_LEN && (n == 2 * SECRET_KEY_LEN || text[2 * SECRET_KEY_LEN] == '\n') &&
        n <= 2 * SECRET_KEY_LEN + 1) {
        rc = SECRET_OK;
        for (int i = 0; i < SECRET_KEY_LEN && rc == SECRET_OK; ++i) {
            int hi = hexval((unsigned char)text[2 * i]), lo = hexval((unsigned char)text[2 * i + 1]);
            if (hi < 0 || lo < 0) rc = SECRET_EBADKEY;
            else g_key[i] = (unsigned char)(hi << 4 | lo);
        }
    }
    secret_wipe(text, sizeof text);
    if (rc != SECRET_OK) {
        secret_wipe(g_key, sizeof g_key);
        return rc;
    }
    if (!mode_ok) vg_log("%s: readable by others than its owner; chmod 600 it", path);
    g_have = 1;
    return SECRET_OK;
}

/* Keys, nonces and salts only from an initialised pool (vg_random.h).
 * The key is made at the first sealing, not at start-up, so by the time
 * someone sets a password the pool is long ready; if not (a password set
 * in the first seconds after a first power-on), that save waits for it a
 * moment, and fails with SECRET_ENORAND rather than seal with less. -1
 * with errno EAGAIN: not ready yet. */
static int random_bytes(void *buf, size_t len) { return vg_random_wait(buf, len, SECRET_RAND_WAIT_MS); }

static secret_rc_t no_random(void) { return errno == EAGAIN ? SECRET_ENORAND : SECRET_ENOKEY; }

/* The bytes for a new key, drawn before g_lock is taken: they may take a
 * moment, and opening a password (a login, a camera) must not wait. */
static secret_rc_t fresh_key(unsigned char key[SECRET_KEY_LEN])
{
    if (random_bytes(key, SECRET_KEY_LEN) == 0) return SECRET_OK;
    secret_rc_t rc = no_random();
    char path[300];
    vg_log("%s: no key made: %s", secret_key_path(path, sizeof path),
           rc == SECRET_ENORAND ? "the kernel's random numbers are not ready yet" : "no random numbers");
    return rc;
}

/* Under g_lock: `key` (fresh_key's) as the key at `path`, written over
 * whatever is there; key_locked makes it only where there is no file (an
 * unreadable one is someone's key, never replaced). */
static secret_rc_t make_key(const char *path, const unsigned char key[SECRET_KEY_LEN])
{
    char text[2 * SECRET_KEY_LEN + 2], err[300];
    for (int i = 0; i < SECRET_KEY_LEN; ++i) snprintf(text + 2 * i, 3, "%02x", key[i]);
    text[2 * SECRET_KEY_LEN] = '\n';
    text[2 * SECRET_KEY_LEN + 1] = 0;
    int rc = config_write_atomic(path, text, 2 * SECRET_KEY_LEN + 1, err, sizeof err);
    secret_wipe(text, sizeof text);
    if (rc < 0) {
        vg_log("cannot make the key for vigil's passwords: %s", err);
        return SECRET_ENOKEY;
    }
    memcpy(g_key, key, SECRET_KEY_LEN);
    g_have = 1;
    vg_log("%s: a new key for the passwords vigil keeps (keep it with the board, not with its backups)", path);
    return SECRET_OK;
}

/* Under g_lock: the key in g_key, read, or made from `fresh` when there
 * is no file. Without `fresh`, `quiet` leaves a missing file unsaid (the
 * caller is about to make one). */
static secret_rc_t key_locked(const unsigned char *fresh, int quiet)
{
    if (g_have) return SECRET_OK;
    char path[300];
    path_locked(path, sizeof path);
    secret_rc_t rc = read_key(path);
    if (rc == SECRET_ENOKEY && fresh) rc = make_key(path, fresh);
    if (rc == SECRET_ENOKEY && quiet) return rc;
    if (rc != SECRET_OK && rc != g_why) {
        g_why = rc;
        vg_log("%s: %s", path, rc == SECRET_ENOKEY ? "no key: the passwords sealed with one cannot be read"
                                                   : "not a key vigil can use (64 hex digits): left as it is, "
                                                     "and the passwords sealed with it cannot be read");
    }
    return rc;
}

/* The key into `out`: read, or (`create`) made when there is no file. */
static secret_rc_t key_get(int create, unsigned char out[SECRET_KEY_LEN])
{
    pthread_mutex_lock(&g_lock);
    secret_rc_t rc = key_locked(NULL, create);
    if (rc == SECRET_OK) memcpy(out, g_key, SECRET_KEY_LEN);
    pthread_mutex_unlock(&g_lock);
    if (rc != SECRET_ENOKEY || !create) return rc;
    unsigned char fresh[SECRET_KEY_LEN];
    rc = fresh_key(fresh);
    if (rc == SECRET_OK) {
        pthread_mutex_lock(&g_lock);
        rc = key_locked(fresh, 0);      /* or the one another thread made meanwhile */
        if (rc == SECRET_OK) memcpy(out, g_key, SECRET_KEY_LEN);
        pthread_mutex_unlock(&g_lock);
    }
    secret_wipe(fresh, sizeof fresh);
    return rc;
}

secret_rc_t secret_ensure_key(void)
{
    unsigned char key[SECRET_KEY_LEN];
    secret_rc_t rc = key_get(1, key);
    secret_wipe(key, sizeof key);
    return rc;
}

int secret_is_sealed(const char *v)
{
    return v && !strncmp(v, SECRET_PREFIX, sizeof SECRET_PREFIX - 1);
}

/* AES-256-GCM under `key`: `prefix` and base64(nonce | ciphertext | tag). */
static secret_rc_t seal_key(const unsigned char *key, const char *prefix, const char *aad, const char *plain,
                            char *out, size_t cap)
{
    if (cap) out[0] = 0;
    size_t len = strlen(plain), pre = strlen(prefix);
    if (len > PLAIN_MAX || cap < SECRET_SEALED_SIZE(len) - sizeof SECRET_PREFIX + 1 + pre) return SECRET_EFORMAT;
    unsigned char buf[NONCE_LEN + PLAIN_MAX + TAG_LEN];
    if (random_bytes(buf, NONCE_LEN) < 0) return no_random();
    mbedtls_gcm_context gcm;
    mbedtls_gcm_init(&gcm);
    int bad = mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, key, 8 * SECRET_KEY_LEN) ||
              mbedtls_gcm_crypt_and_tag(&gcm, MBEDTLS_GCM_ENCRYPT, len, buf, NONCE_LEN, (const unsigned char *)aad,
                                        strlen(aad), (const unsigned char *)plain, buf + NONCE_LEN, TAG_LEN,
                                        buf + NONCE_LEN + len);
    mbedtls_gcm_free(&gcm);
    size_t olen = 0;
    if (!bad) {
        memcpy(out, prefix, pre);
        bad = mbedtls_base64_encode((unsigned char *)out + pre, cap - pre, &olen, buf, NONCE_LEN + len + TAG_LEN);
    }
    secret_wipe(buf, sizeof buf);
    if (bad) {
        if (cap) out[0] = 0;
        return SECRET_EFORMAT;
    }
    out[pre + olen] = 0;
    return SECRET_OK;
}

/* The base64 part of `in` (after `prefix`) into buf: its length, or 0. */
static size_t unwrap(const char *prefix, const char *in, unsigned char *buf, size_t cap)
{
    size_t pre = strlen(prefix), n = 0;
    if (strncmp(in, prefix, pre) != 0) return 0;
    const char *b64 = in + pre;
    if (mbedtls_base64_decode(buf, cap, &n, (const unsigned char *)b64, strlen(b64)) || n < NONCE_LEN + TAG_LEN)
        return 0;
    return n;
}

static secret_rc_t open_key(const unsigned char *key, unsigned char *buf, size_t n, const char *aad, char *out,
                            size_t cap)
{
    size_t len = n - NONCE_LEN - TAG_LEN;
    if (len >= cap) return SECRET_EFORMAT;
    mbedtls_gcm_context gcm;
    mbedtls_gcm_init(&gcm);
    int bad = mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, key, 8 * SECRET_KEY_LEN);
    if (!bad)
        bad = mbedtls_gcm_auth_decrypt(&gcm, len, buf, NONCE_LEN, (const unsigned char *)aad, strlen(aad),
                                       buf + NONCE_LEN + len, TAG_LEN, buf + NONCE_LEN, (unsigned char *)out);
    mbedtls_gcm_free(&gcm);
    if (bad || memchr(out, 0, len)) {
        secret_wipe(out, len < cap ? len : cap);
        out[0] = 0;
        return SECRET_EAUTH;
    }
    out[len] = 0;
    return SECRET_OK;
}

secret_rc_t secret_seal(const char *aad, const char *plain, char *out, size_t cap)
{
    if (cap) out[0] = 0;
    size_t len = strlen(plain);
    if (len > PLAIN_MAX || cap < SECRET_SEALED_SIZE(len)) return SECRET_EFORMAT;
    unsigned char key[SECRET_KEY_LEN];
    secret_rc_t rc = key_get(1, key);
    if (rc != SECRET_OK) return rc;
    rc = seal_key(key, SECRET_PREFIX, aad, plain, out, cap);
    secret_wipe(key, sizeof key);
    return rc;
}

secret_rc_t secret_open(const char *aad, const char *in, char *out, size_t cap)
{
    if (cap) out[0] = 0;
    if (!secret_is_sealed(in) || !cap) return SECRET_EFORMAT;
    unsigned char buf[NONCE_LEN + PLAIN_MAX + TAG_LEN];
    size_t n = unwrap(SECRET_PREFIX, in, buf, sizeof buf);
    if (!n) return SECRET_EFORMAT;
    if (n - NONCE_LEN - TAG_LEN >= cap) return SECRET_EFORMAT;
    unsigned char key[SECRET_KEY_LEN];
    secret_rc_t rc = key_get(0, key);
    if (rc == SECRET_OK) rc = open_key(key, buf, n, aad, out, cap);
    secret_wipe(key, sizeof key);
    secret_wipe(buf, sizeof buf);
    return rc;
}

/* ---- a key of one's own: configuration exports (docs/security.md) ---------------------- */

secret_rc_t secret_seal_with(const unsigned char key[SECRET_KEY_LEN], const char *aad, const char *plain, char *out,
                             size_t cap)
{
    return seal_key(key, SECRET_EXPORT_PREFIX, aad, plain, out, cap);
}

secret_rc_t secret_open_with(const unsigned char key[SECRET_KEY_LEN], const char *aad, const char *in, char *out,
                             size_t cap)
{
    if (cap) out[0] = 0;
    if (!cap) return SECRET_EFORMAT;
    unsigned char buf[NONCE_LEN + PLAIN_MAX + TAG_LEN];
    size_t n = unwrap(SECRET_EXPORT_PREFIX, in, buf, sizeof buf);
    secret_rc_t rc = n ? open_key(key, buf, n, aad, out, cap) : SECRET_EFORMAT;
    secret_wipe(buf, sizeof buf);
    return rc;
}

int secret_is_export_sealed(const char *v)
{
    return v && !strncmp(v, SECRET_EXPORT_PREFIX, sizeof SECRET_EXPORT_PREFIX - 1);
}

int secret_derive(const char *password, const unsigned char *salt, size_t salt_len, unsigned iterations,
                  unsigned char key[SECRET_KEY_LEN])
{
#if MBEDTLS_VERSION_NUMBER >= 0x03030000
    return mbedtls_pkcs5_pbkdf2_hmac_ext(MBEDTLS_MD_SHA256, (const unsigned char *)password, strlen(password), salt,
                                         salt_len, iterations, SECRET_KEY_LEN, key) == 0
               ? 0
               : -1;
#else
    /* mbedTLS before 3.3 (Debian's and Ubuntu's 2.28): the HMAC context is
     * the caller's. */
    mbedtls_md_context_t md;
    mbedtls_md_init(&md);
    int rc = mbedtls_md_setup(&md, mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 1);
    if (rc == 0)
        rc = mbedtls_pkcs5_pbkdf2_hmac(&md, (const unsigned char *)password, strlen(password), salt, salt_len,
                                       iterations, SECRET_KEY_LEN, key);
    mbedtls_md_free(&md);
    return rc == 0 ? 0 : -1;
#endif
}

int secret_random(void *buf, size_t len) { return random_bytes(buf, len); }

secret_rc_t secret_new_key(void)
{
    unsigned char fresh[SECRET_KEY_LEN];
    secret_rc_t rc = fresh_key(fresh);
    if (rc != SECRET_OK) return rc;     /* the old key is kept */
    char path[300];
    pthread_mutex_lock(&g_lock);
    path_locked(path, sizeof path);
    unsigned char old[SECRET_KEY_LEN];
    int had = g_have;
    memcpy(old, g_key, sizeof old);
    g_have = 0;
    /* make_key writes over the file: here, and only here, replacing a key
     * is what is asked for (a reset: what it sealed is gone with it). */
    rc = make_key(path, fresh);
    if (rc != SECRET_OK && had) {
        memcpy(g_key, old, sizeof old);
        g_have = 1;
    }
    g_why = SECRET_OK;
    pthread_mutex_unlock(&g_lock);
    secret_wipe(old, sizeof old);
    secret_wipe(fresh, sizeof fresh);
    return rc;
}

const char *secret_strerror(secret_rc_t rc)
{
    switch (rc) {
    case SECRET_OK:      return "ok";
    case SECRET_ENOKEY:  return "no key (" SECRET_FILE ")";
    case SECRET_EBADKEY: return "the key file (" SECRET_FILE ") is unusable";
    case SECRET_EAUTH:   return "sealed with another key, or for another setting";
    case SECRET_EFORMAT: return "not a sealed value";
    case SECRET_ENOMEM:  return "out of memory";
    case SECRET_ENORAND: return "no random numbers yet (the system has just started): try again in a moment";
    }
    return "?";
}
