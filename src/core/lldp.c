/* SPDX-License-Identifier: GPL-3.0-or-later */
/* lldp.c — LLDP frames (lldp.h). */
#include "lldp.h"

#include <stdio.h>
#include <string.h>

const uint8_t lldp_mcast[6] = { 0x01, 0x80, 0xc2, 0x00, 0x00, 0x0e };

enum {
    T_END = 0, T_CHASSIS = 1, T_PORT = 2, T_TTL = 3, T_PORT_DESC = 4, T_SYSNAME = 5, T_SYSDESC = 6,
    T_CAPS = 7, T_MGMT = 8, T_ORG = 127,
};

/* A TLV: 7 bits of type, 9 of length, the value. */
static int put_tlv(uint8_t *f, size_t cap, size_t *at, unsigned type, const void *v, size_t len)
{
    if (len > 511 || *at + 2 + len > cap) return -1;
    f[(*at)++] = (uint8_t)(type << 1 | len >> 8);
    f[(*at)++] = (uint8_t)len;
    if (len) memcpy(f + *at, v, len);
    *at += len;
    return 0;
}

static int put_sub(uint8_t *f, size_t cap, size_t *at, unsigned type, uint8_t sub, const void *v, size_t len)
{
    uint8_t b[256];
    if (len + 1 > sizeof b) len = sizeof b - 1;
    b[0] = sub;
    memcpy(b + 1, v, len);
    return put_tlv(f, cap, at, type, b, len + 1);
}

static size_t clamp_len(const char *s, size_t max)
{
    size_t n = strlen(s);
    return n > max ? max : n;
}

size_t lldp_build(const lldp_local_t *l, uint8_t *f, size_t cap)
{
    size_t at = 0;
    if (cap < 14) return 0;
    memcpy(f, lldp_mcast, 6);
    memcpy(f + 6, l->mac, 6);
    f[12] = LLDP_ETHERTYPE >> 8;
    f[13] = LLDP_ETHERTYPE & 0xff;
    at = 14;
    uint8_t ttl[2] = { (uint8_t)((l->ttl > 65535 ? 65535 : l->ttl) >> 8), (uint8_t)(l->ttl > 65535 ? 255 : l->ttl) };
    /* Each string at most 255 bytes (the subtype's octet is in the 256). */
    if (put_sub(f, cap, &at, T_CHASSIS, 4, l->mac, 6) < 0 ||
        put_sub(f, cap, &at, T_PORT, 5, l->ifname, clamp_len(l->ifname, 255)) < 0 ||
        put_tlv(f, cap, &at, T_TTL, ttl, 2) < 0)
        return 0;
    if (l->ttl) {
        if (put_tlv(f, cap, &at, T_PORT_DESC, l->ifname, clamp_len(l->ifname, 255)) < 0 ||
            (l->sysname[0] && put_tlv(f, cap, &at, T_SYSNAME, l->sysname, clamp_len(l->sysname, 255)) < 0) ||
            (l->sysdesc[0] && put_tlv(f, cap, &at, T_SYSDESC, l->sysdesc, clamp_len(l->sysdesc, 255)) < 0))
            return 0;
        uint8_t caps[4] = { 0, LLDP_CAP_STATION, 0, LLDP_CAP_STATION };
        if (put_tlv(f, cap, &at, T_CAPS, caps, 4) < 0) return 0;
        if (l->ipv4) {
            /* Address string length, IANA family 1 (IPv4), the address;
             * interface numbering 2 (ifIndex), the number; no OID. */
            uint8_t m[12];
            m[0] = 5;
            m[1] = 1;
            memcpy(m + 2, &l->ipv4, 4);
            m[6] = 2;
            m[7] = (uint8_t)(l->ifindex >> 24);
            m[8] = (uint8_t)(l->ifindex >> 16);
            m[9] = (uint8_t)(l->ifindex >> 8);
            m[10] = (uint8_t)l->ifindex;
            m[11] = 0;
            if (put_tlv(f, cap, &at, T_MGMT, m, sizeof m) < 0) return 0;
        }
    }
    if (put_tlv(f, cap, &at, T_END, NULL, 0) < 0) return 0;
    /* The minimum Ethernet frame (without its FCS): padding after End. */
    while (at < 60 && at < cap) f[at++] = 0;
    return at;
}

static void mac_text(const uint8_t *m, char *out, size_t cap)
{
    snprintf(out, cap, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
}

/* Printable text: control bytes and the bytes of other encodings as '?',
 * so that nothing a neighbour says reaches a page or a log raw. */
static void text_of(const uint8_t *v, size_t len, char *out, size_t cap)
{
    size_t k = 0;
    for (size_t i = 0; i < len && k + 1 < cap; ++i) out[k++] = v[i] >= 0x20 && v[i] < 0x7f ? (char)v[i] : '?';
    while (k && out[k - 1] == ' ') --k;
    out[k] = 0;
}

static void addr_text(uint8_t family, const uint8_t *a, size_t len, char *out, size_t cap)
{
    if (family == 1 && len == 4) {
        snprintf(out, cap, "%u.%u.%u.%u", a[0], a[1], a[2], a[3]);
    } else if (family == 2 && len == 16) {
        size_t k = 0;
        for (int i = 0; i < 16 && k + 6 < cap; i += 2)
            k += (size_t)snprintf(out + k, cap - k, "%s%x", i ? ":" : "", (unsigned)(a[i] << 8 | a[i + 1]));
    } else if (family == 6 && len == 6) {
        mac_text(a, out, cap);
    } else {
        out[0] = 0;
    }
}

/* Chassis and Port IDs: a MAC (chassis 4, port 3), a network address
 * (chassis 5, port 4), otherwise text. */
static void id_text(int chassis, const uint8_t *v, size_t len, char *out, size_t cap)
{
    uint8_t sub = v[0];
    if (sub == (chassis ? 4 : 3) && len == 7) {
        mac_text(v + 1, out, cap);
    } else if (sub == (chassis ? 5 : 4) && len >= 2) {
        addr_text(v[1], v + 2, len - 2, out, cap);
        if (!out[0]) text_of(v + 1, len - 1, out, cap);
    } else {
        text_of(v + 1, len - 1, out, cap);
    }
}

int lldp_parse(const uint8_t *f, size_t len, lldp_neighbor_t *n)
{
    memset(n, 0, sizeof *n);
    if (len < 14) return -1;
    static const uint8_t group[5] = { 0x01, 0x80, 0xc2, 0x00, 0x00 };
    if (memcmp(f, group, 5) || (f[5] != 0x0e && f[5] != 0x03 && f[5] != 0x00)) return -1;
    memcpy(n->src, f + 6, 6);
    size_t at = 12;
    if (f[at] == 0x81 && f[at + 1] == 0x00) at += 4;    /* an 802.1Q tag */
    if (at + 2 > len || (f[at] << 8 | f[at + 1]) != LLDP_ETHERTYPE) return -1;
    at += 2;
    for (int i = 0;; ++i) {
        if (at + 2 > len) return -1;
        unsigned type = f[at] >> 1, l = (unsigned)(f[at] & 1) << 8 | f[at + 1];
        at += 2;
        if (at + l > len) return -1;
        const uint8_t *v = f + at;
        at += l;
        /* Chassis, Port, TTL first, once each (802.1AB 8.2): a later one
         * would replace the identity or the time the frame began with. */
        if (i < 3 ? type != (unsigned)(i + 1) : type >= T_CHASSIS && type <= T_TTL) return -1;
        switch (type) {
        case T_END:
            return l == 0 ? 0 : -1;
        case T_CHASSIS:
        case T_PORT:
            if (l < 2 || l > 256) return -1;
            id_text(type == T_CHASSIS, v, l, type == T_CHASSIS ? n->chassis : n->port,
                    type == T_CHASSIS ? sizeof n->chassis : sizeof n->port);
            break;
        case T_TTL:
            if (l != 2) return -1;
            n->ttl = (unsigned)(v[0] << 8 | v[1]);
            break;
        case T_PORT_DESC: text_of(v, l, n->port_desc, sizeof n->port_desc); break;
        case T_SYSNAME: text_of(v, l, n->sysname, sizeof n->sysname); break;
        case T_SYSDESC: text_of(v, l, n->sysdesc, sizeof n->sysdesc); break;
        case T_CAPS:
            if (l == 4) {
                n->caps = (unsigned)(v[0] << 8 | v[1]);
                n->caps_on = (unsigned)(v[2] << 8 | v[3]);
            }
            break;
        case T_MGMT:
            /* Address string length (family octet included), family, address. */
            if (!n->mgmt[0] && l >= 2 && v[0] >= 2 && (size_t)v[0] + 1 <= l)
                addr_text(v[1], v + 2, (size_t)v[0] - 1, n->mgmt, sizeof n->mgmt);
            break;
        case T_ORG:
            /* IEEE 802.1 (00-80-c2), subtype 1: the Port VLAN ID. */
            if (l == 6 && v[0] == 0x00 && v[1] == 0x80 && v[2] == 0xc2 && v[3] == 1) n->vlan = v[4] << 8 | v[5];
            break;
        default:
            break;
        }
    }
}

size_t lldp_caps_text(unsigned caps, char *out, size_t cap)
{
    static const char *const names[] = { "other", "repeater", "bridge", "access point", "router",
                                         "telephone", "DOCSIS", "station" };
    size_t k = 0;
    if (!cap) return 0;
    out[0] = 0;
    for (unsigned b = 0; b < 8; ++b)
        if (caps & 1u << b) {
            int w = snprintf(out + k, cap > k ? cap - k : 0, "%s%s", k ? ", " : "", names[b]);
            if (w < 0 || (size_t)w >= cap - k) break;
            k += (size_t)w;
        }
    return k;
}
