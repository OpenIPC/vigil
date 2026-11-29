/* SPDX-License-Identifier: GPL-3.0-or-later */
/* plate_onvif.h — licence plates in a camera's ONVIF analytics metadata.
 *
 * ONVIF Streaming Specification (metadata streaming) and Analytics Service
 * Specification, schema metadatastream.xsd: the metadata is an RTP track
 * of the camera's stream (SDP m=application, a=rtpmap:<pt>
 * vnd.onvif.metadata/90000; older cameras: x-onvif-metadata), each
 * tt:MetadataStream document cut into RTP packets, the marker bit on its
 * last. A document's scene description is
 *
 *   tt:MetadataStream/tt:VideoAnalytics/tt:Frame UtcTime=...
 *     tt:Object ObjectId=...
 *       tt:Appearance
 *         tt:VehicleInfo/tt:Type (Car, Bus, Truck, ...)
 *         tt:LicensePlateInfo
 *           tt:PlateNumber Likelihood=...   the plate (tt:StringLikelihood)
 *           tt:PlateType                    Normal, Police, Diplomat, Temporary
 *           tt:CountryCode
 *           tt:IssuingEntity
 *
 * Elements are found by their local name (any prefix, any namespace
 * declaration), with disc_proto.h's tolerant scanner, the one vigil reads
 * every other ONVIF answer with: no DTD, the five entities, numeric
 * character references in the plate decoded. A LicensePlateInfo outside
 * an Object (a vendor's own layout) is taken too, without an object id.
 * Documents without "PlateNumber" in them are not parsed at all: a camera
 * may send one with every frame.
 */
#ifndef PLATE_ONVIF_H
#define PLATE_ONVIF_H

#include <stddef.h>
#include <stdint.h>

#include "plate.h"

#define PLATE_DOC_MAX  (128u << 10)     /* a metadata document's most */
#define PLATE_DOC_MAXP 16               /* plates taken from one document */

/* The plates of a metadata document (out[i].ch and src left to the
 * caller; time_us 0: now). How many, at most `max`. */
int plate_onvif_parse(const char *xml, size_t len, plate_t *out, int max);

/* RTP packets of the metadata track into documents. */
typedef struct {
    char    *buf;
    size_t   len, cap;
    uint16_t seq;
    int      have_seq;
    int      broken;                    /* a packet lost, or too long: dropped until the next marker */
    uint64_t docs, dropped;
} plate_depay_t;

void plate_depay_init(plate_depay_t *d);
void plate_depay_free(plate_depay_t *d);
/* One RTP packet (header included). 1 when it ended a whole document
 * (*doc, *len: valid until the next call), 0 not yet, -1 not RTP. */
int plate_depay_push(plate_depay_t *d, const uint8_t *pkt, size_t n, const char **doc, size_t *len);

/* Is this SDP rtpmap encoding ("vnd.onvif.metadata/90000") ONVIF's metadata? */
int plate_onvif_rtpmap(const char *encoding);

#endif /* PLATE_ONVIF_H */
