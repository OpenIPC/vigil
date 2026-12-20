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

#include "det_box.h"
#include "plate.h"

#define PLATE_DOC_MAX  (128u << 10)     /* a metadata document's most */
#define PLATE_DOC_MAXP 16               /* plates taken from one document */

/* The plates of a metadata document (out[i].ch and src left to the
 * caller; time_us 0: now). How many, at most `max`. */
int plate_onvif_parse(const char *xml, size_t len, plate_t *out, int max);

/* The scene's objects with a box (det_box.h), any kind: each tt:Object's
 * tt:Appearance/tt:Shape/tt:BoundingBox (left, top, right, bottom), in
 * ONVIF's frame (-1..1 each way, y up; Analytics Service Specification,
 * the normalised frame) after the document's tt:Transformation (a
 * tt:Translate and a tt:Scale: frame = coordinate * scale + translate;
 * none: the coordinates are the frame's), as fractions of the picture
 * from its top left; its kind from tt:Class (tt:Type, or a
 * tt:ClassCandidate's: Human, Face, Vehicle and the vehicle types,
 * LicensePlate, Animal) as a REC_EV_* type, an object with no class a
 * motion's (what moved, unclassified: OpenIPC majestic's motion boxes),
 * one of another class left out. Documents without "BoundingBox" are not
 * parsed. How many, at most `max`. */
typedef struct {
    int       type;                     /* REC_EV_* */
    det_box_t box;
} onvif_obj_t;
int onvif_objects_parse(const char *xml, size_t len, onvif_obj_t *out, int max);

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
