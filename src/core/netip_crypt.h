/* SPDX-License-Identifier: GPL-3.0-or-later */
/* netip_crypt.h — NETIP's encryption as XM devices speak it, the device's
 * side (docs/security.md, "NETIP encryption"): an RSA-1024 key the client
 * wraps its login and a key of its own with, and AES-128 on the messages'
 * bodies after it. As read in an XM camera's program and in the NetSdk of
 * XM's VMS client.
 *
 * Its limits are the protocol's: 1024 bits, PKCS#1 v1.5, CBC with an IV of
 * zeros, nothing that proves who the device is or that a body was not
 * changed, the pictures left in the clear. It keeps a login's hash and the
 * settings from someone who listens, no more. */
#ifndef NETIP_CRYPT_H
#define NETIP_CRYPT_H

#include <stddef.h>
#include <stdint.h>

#define NETIP_RSA_BITS  1024
#define NETIP_RSA_HEX   (NETIP_RSA_BITS / 4)        /* what is wrapped, as text */
#define NETIP_RSA_MAX   (NETIP_RSA_BITS / 8 - 11)   /* the longest text one holds */
#define NETIP_AES_KEY   16

/* Make this run's RSA key, kept in memory only. Slow (a second or more on
 * a small board), and waits for the kernel's random numbers: on a thread of
 * its own. `stop`, asked meanwhile, ends it early. 0 (made, or there
 * already), or -1. */
int netip_rsa_make(int (*stop)(void));
/* Its public half as XM's devices give it, "<modulus>,<exponent>" in hex.
 * 0, or -1: there is none yet. */
int netip_rsa_public(char *out, size_t cap);
/* What a client wrapped with it: NETIP_RSA_HEX digits, into `out` as text.
 * Its length, or -1. Thread-safe. */
int netip_rsa_open(const char *hex, char *out, size_t cap);

/* The messages that stay in the clear, as a device tells its clients
 * (NotEncryptMsgID): `*n` ids. */
const uint16_t *netip_clear_ids(size_t *n);
int             netip_is_clear(int msgid);

/* A body encrypted, or opened: malloc'd, `*out_len` its length. Sealed, it
 * is base64 text and a NUL, both counted. Opened, it still has the zeros
 * it was padded with, and one more behind it, not counted. NULL: no
 * memory, or not such a body. */
char    *netip_body_seal(const uint8_t key[NETIP_AES_KEY], const void *in, size_t len, size_t *out_len);
uint8_t *netip_body_open(const uint8_t key[NETIP_AES_KEY], const void *in, size_t len, size_t *out_len);

#endif /* NETIP_CRYPT_H */
