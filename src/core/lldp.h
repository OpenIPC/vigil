/* SPDX-License-Identifier: GPL-3.0-or-later */
/* lldp.h — LLDP frames (IEEE 802.1AB): the one this recorder sends and
 * what a neighbour's says. Pure: the sending and receiving are
 * src/sys/mgmt_lldp.c's.
 *
 * Sent: the nearest-bridge address 01:80:c2:00:00:0e, EtherType 0x88cc;
 * Chassis ID the interface's MAC (subtype 4), Port ID its name (subtype
 * 5), TTL, Port Description, System Name (the host name), System
 * Description, System Capabilities (a station only) and, when the
 * interface has one, its IPv4 Management Address (by ifIndex). A TTL of 0
 * is the shutdown frame: neighbours forget this one at once.
 *
 * Read from a neighbour: those, the IEEE 802.1 Port VLAN ID, and nothing
 * else (other organisation TLVs are skipped). */
#ifndef LLDP_H
#define LLDP_H

#include <stddef.h>
#include <stdint.h>

#define LLDP_ETHERTYPE  0x88cc
#define LLDP_FRAME_MAX  1500

extern const uint8_t lldp_mcast[6];

/* System Capabilities bits (802.1AB 8.5.8). */
#define LLDP_CAP_OTHER    0x0001
#define LLDP_CAP_REPEATER 0x0002
#define LLDP_CAP_BRIDGE   0x0004
#define LLDP_CAP_WLAN_AP  0x0008
#define LLDP_CAP_ROUTER   0x0010
#define LLDP_CAP_PHONE    0x0020
#define LLDP_CAP_DOCSIS   0x0040
#define LLDP_CAP_STATION  0x0080

typedef struct {
    uint8_t  mac[6];
    char     ifname[32];
    char     sysname[64];
    char     sysdesc[128];
    uint32_t ipv4;                  /* network order; 0: none */
    uint32_t ifindex;
    unsigned ttl;                   /* seconds, 0..65535; 0 the shutdown frame */
} lldp_local_t;

typedef struct {
    char     chassis[64];           /* a MAC as aa:bb:cc:dd:ee:ff, an address, or the text */
    char     port[64];              /* the same */
    char     port_desc[64];
    char     sysname[64];
    char     sysdesc[128];
    char     mgmt[48];              /* the first management address (IPv4 or IPv6, as text) */
    unsigned caps, caps_on;         /* System Capabilities: had, enabled */
    unsigned ttl;
    int      vlan;                  /* IEEE 802.1 Port VLAN ID; 0 none */
    uint8_t  src[6];                /* the frame's source MAC */
} lldp_neighbor_t;

/* The whole Ethernet frame: its length, or 0 when it does not fit. */
size_t lldp_build(const lldp_local_t *l, uint8_t *frame, size_t cap);

/* A received frame (Ethernet header first, an 802.1Q tag allowed):
 * 0, or -1 when it is not a well-formed LLDPDU (the three mandatory TLVs
 * first, in order, and an End) or not sent to one of LLDP's link-local
 * multicast addresses (nearest bridge 01-80-C2-00-00-0E, nearest
 * non-TPMR bridge -03, nearest customer bridge -00): a unicast frame is
 * nobody's neighbour announcement. */
int lldp_parse(const uint8_t *frame, size_t len, lldp_neighbor_t *n);

/* "bridge, router" for the capability bits; the text's length. */
size_t lldp_caps_text(unsigned caps, char *out, size_t cap);

#endif
