/* SPDX-License-Identifier: GPL-3.0-or-later */
/* <ifaddrs.h> on Windows: each adapter's IPv4 addresses
 * (GetAdaptersAddresses), named by the adapter's friendly name
 * ("Ethernet"), which net/if.h's if_nametoindex takes too. */
#ifndef VG_W32_IFADDRS_H
#define VG_W32_IFADDRS_H
#include "vg_w32.h"

struct ifaddrs {
    struct ifaddrs  *ifa_next;
    char            *ifa_name;
    unsigned int     ifa_flags;
    struct sockaddr *ifa_addr, *ifa_netmask, *ifa_broadaddr;
    void            *ifa_data;
};
#define ifa_dstaddr ifa_broadaddr

int  vg_w32_getifaddrs(struct ifaddrs **out);
void vg_w32_freeifaddrs(struct ifaddrs *ifa);
#define getifaddrs  vg_w32_getifaddrs
#define freeifaddrs vg_w32_freeifaddrs
#endif
