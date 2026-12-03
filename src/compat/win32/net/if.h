/* SPDX-License-Identifier: GPL-3.0-or-later */
/* <net/if.h> on Windows: the flags ifaddrs.h sets, and an interface's
 * index by its friendly name. */
#ifndef VG_W32_NET_IF_H
#define VG_W32_NET_IF_H
#include "vg_w32.h"

/* ws2ipdef.h has IFF_UP, IFF_BROADCAST, IFF_LOOPBACK, IFF_MULTICAST */
#ifndef IFF_RUNNING
#define IFF_RUNNING     0x8000
#endif
#ifndef IF_NAMESIZE
#define IF_NAMESIZE 256
#endif
#ifndef IFNAMSIZ
#define IFNAMSIZ IF_NAMESIZE
#endif

unsigned vg_w32_if_nametoindex(const char *name);
#define if_nametoindex vg_w32_if_nametoindex
#endif
