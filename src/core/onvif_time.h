/* SPDX-License-Identifier: GPL-3.0-or-later */
/* onvif_time.h — the clocks of the cameras vigil reaches by RTSP, set over
 * ONVIF (cameras[].time_sync): GetSystemDateAndTime, and when the camera is
 * more than a second off, or its local time is not the recorder's,
 * SetSystemDateAndTime. NETIP, Dahua and Hikvision cameras' clocks are set
 * on the connection their source has instead.
 *
 * One thread for all the cameras, started with the first and idle until
 * one comes online (onvif_time_online) or its next turn (clock_sync.h). A
 * camera that does not answer is asked again after ONVIF_TIME_RETRY_MIN_S,
 * twice as long each time up to ONVIF_TIME_RETRY_S; one that refuses, with
 * its next connection or turn. Each outcome is logged once. */
#ifndef ONVIF_TIME_H
#define ONVIF_TIME_H

#include "cam_addr.h"

#define ONVIF_TIME_RETRY_MIN_S 15
#define ONVIF_TIME_RETRY_S     600

/* Channel `ch`'s (0-based) camera and its ONVIF device service's address
 * ("" or NULL: found as the events' is); `cam` NULL: none, or its clock is
 * left alone. The same camera again changes nothing. */
void onvif_time_set(int ch, const cam_addr_t *cam, const char *onvif_url);
/* Its stream has just connected; the channel's camera is gone. */
void onvif_time_online(int ch);
void onvif_time_gone(int ch);
/* All off and the thread ended, on the way out. */
void onvif_time_stop(void);

#endif
