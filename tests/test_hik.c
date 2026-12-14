/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_hik.c — Hikvision (hik_proto.h, hik_isapi.h, the hikvision camera
 * address): SADP against the published capture of a DS-2CD2432F-IW and a
 * newer firmware's answer, the ISAPI documents, the alert stream cut at
 * every byte, the PTZ and time documents, and the HTTP client against a
 * small device on a local socket: Digest checked against its MD5, a
 * locked account, an unsupported resource, a chunked alert stream. */
#define _DEFAULT_SOURCE
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sys/socket.h>

#include "cam_events.h"
#include "cam_url.h"
#include "channel.h"
#include "disc_proto.h"
#include "hal_capture.h"
#include "hik_isapi.h"
#include "hik_proto.h"
#include "md5.h"
#include "source.h"

static int g_fail, g_checks;
#define CHECK(cond, ...) do { ++g_checks; if (!(cond)) { ++g_fail; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

/* source.c lists the capture source; no HAL here. */
int hal_cap_start(int in, int ch, hal_cap_cb cb, void *user) { (void)in; (void)ch; (void)cb; (void)user; return -1; }
void hal_cap_stop(int in) { (void)in; }
int  hal_cap_sub_start(int in, hal_cap_cb cb, void *user) { (void)in; (void)cb; (void)user; return -1; }
void hal_cap_sub_stop(int in) { (void)in; }
int  hal_cap_force_idr(int in, int sub) { (void)in; (void)sub; return -1; }
void hal_cap_status(int in, hal_cap_status_t *st) { (void)in; *st = (hal_cap_status_t){ 0 }; }

/* ---- SADP --------------------------------------------------------------------------- */

/* sergei.nz, "Reverse engineering Hikvision SADP Tool": a DS-2CD2432F-IW's answer. */
static const char k_match[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<ProbeMatch><Uuid>FC25924E-AFE2-49E6-ACC9-F84A6859054D</Uuid>\n"
    "<Types>inquiry</Types>\n<DeviceType>38930</DeviceType>\n"
    "<DeviceDescription>DS-2CD2432F-IW</DeviceDescription>\n"
    "<DeviceSN>DS-2CD2432F-IW20150126CCCH502126167</DeviceSN>\n"
    "<CommandPort>8000</CommandPort>\n<HttpPort>80</HttpPort>\n<MAC>c0-56-e3-fe-42-92</MAC>\n"
    "<IPv4Address>10.1.1.251</IPv4Address>\n<IPv4SubnetMask>255.255.255.0</IPv4SubnetMask>\n"
    "<IPv4Gateway>10.1.1.1</IPv4Gateway>\n<IPv6Address>::</IPv6Address>\n<IPv6Gateway>::</IPv6Gateway>\n"
    "<IPv6MaskLen>64</IPv6MaskLen>\n<DHCP>false</DHCP>\n<AnalogChannelNum>0</AnalogChannelNum>\n"
    "<DigitalChannelNum>1</DigitalChannelNum>\n<SoftwareVersion>V5.2.5build 141201</SoftwareVersion>\n"
    "<DSPVersion>V5.0, build 140714</DSPVersion>\n<BootTime>2016-03-06 09:18:17</BootTime>\n</ProbeMatch>";

static void test_sadp(void)
{
    char buf[256];
    size_t n = hik_sadp_probe(buf, sizeof buf, "13A888A9-F1B1-4020-AE9F-05607682D23B");
    CHECK(n && !strcmp(buf, "<?xml version=\"1.0\" encoding=\"utf-8\"?><Probe><Uuid>13A888A9-F1B1-4020-AE9F-"
                            "05607682D23B</Uuid><Types>inquiry</Types></Probe>"), "probe %s", buf);
    CHECK(hik_sadp_probe(buf, 40, "13A888A9-F1B1-4020-AE9F-05607682D23B") == 0, "a short buffer");

    disc_device_t d;
    CHECK(hik_sadp_parse(k_match, sizeof k_match - 1, &d) == 0, "the capture parses");
    CHECK(!strcmp(d.ip, "10.1.1.251") && !strcmp(d.mask, "255.255.255.0") && !strcmp(d.gateway, "10.1.1.1"),
          "address %s %s %s", d.ip, d.mask, d.gateway);
    CHECK(!strcmp(d.mac, "c0:56:e3:fe:42:92"), "mac %s", d.mac);
    CHECK(d.dhcp == 0 && d.http_port == 80 && d.sdk_port == 8000 && d.channels == 1 && !d.inactive,
          "dhcp %d http %d sdk %d ch %d", d.dhcp, d.http_port, d.sdk_port, d.channels);
    CHECK(!strcmp(d.vendor, "Hikvision") && !strcmp(d.model, "DS-2CD2432F-IW") && !d.name[0],
          "vendor %s model %s name '%s' (no DeviceName: no host name)", d.vendor, d.model, d.name);
    CHECK(!strcmp(d.serial, "DS-2CD2432F-IW20150126CCCH502126167") && !strcmp(d.version, "V5.2.5build 141201"),
          "serial %s version %s", d.serial, d.version);
    CHECK(d.protos == DISC_SADP, "protos %u", d.protos);
    for (size_t cut = 0; cut + 1 < sizeof k_match - 1; cut += 37)
        CHECK(hik_sadp_parse(k_match, cut, &d) < 0 || d.ip[0], "a cut answer at %zu", cut);

    /* Newer firmware: a name, Activated false, channels of an NVR. */
    static const char newer[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?><ProbeMatch><Uuid>X</Uuid><Types>inquiry</Types>"
        "<DeviceType>139665</DeviceType><DeviceDescription>DS-7608NI-K2</DeviceDescription>"
        "<DeviceSN>DS-7608NI-K20200101CCWRE1234</DeviceSN><CommandPort>8000</CommandPort><HttpPort>8080</HttpPort>"
        "<MAC>44-19-B6-00-11-22</MAC><IPv4Address>192.168.1.64</IPv4Address><IPv4SubnetMask>255.255.255.0"
        "</IPv4SubnetMask><IPv4Gateway>192.168.1.1</IPv4Gateway><DHCP>true</DHCP><AnalogChannelNum>0"
        "</AnalogChannelNum><DigitalChannelNum>8</DigitalChannelNum><SoftwareVersion>V4.30.085build 200916"
        "</SoftwareVersion><Activated>false</Activated><DeviceName>Shop NVR</DeviceName>"
        "<SDKOverTLSPort>8443</SDKOverTLSPort></ProbeMatch>";
    CHECK(hik_sadp_parse(newer, sizeof newer - 1, &d) == 0 && d.inactive && d.dhcp == 1 && d.channels == 8 &&
          d.http_port == 8080 && !strcmp(d.name, "Shop NVR") && !strcmp(d.mac, "44:19:b6:00:11:22"),
          "newer: inactive %d dhcp %d ch %d http %d name %s mac %s", d.inactive, d.dhcp, d.channels, d.http_port,
          d.name, d.mac);

    /* Our own inquiry echoed back, and other protocols' XML, are not devices. */
    CHECK(hik_sadp_parse(buf, strlen(buf), &d) < 0, "an inquiry is no answer");
    static const char onvif[] = "<s:Envelope><s:Body><d:ProbeMatches/></s:Body></s:Envelope>";
    CHECK(hik_sadp_parse(onvif, sizeof onvif - 1, &d) < 0, "ONVIF's ProbeMatches");
    static const char noip[] = "<ProbeMatch><DeviceSN>x</DeviceSN></ProbeMatch>";
    CHECK(hik_sadp_parse(noip, sizeof noip - 1, &d) < 0, "no address");

    /* The bits and names. */
    CHECK(disc_proto_bits("sadp") == DISC_SADP && disc_proto_bits("hikvision") == DISC_SADP &&
          (disc_proto_bits("all") & DISC_SADP) && !strcmp(disc_proto_name(DISC_SADP), "sadp"), "names");

    /* Merged with its ONVIF answer: Hikvision's ports kept. */
    disc_device_t a, b;
    hik_sadp_parse(k_match, sizeof k_match - 1, &a);
    memset(&b, 0, sizeof b);
    b.dhcp = -1;
    b.protos = DISC_ONVIF;
    snprintf(b.ip, sizeof b.ip, "10.1.1.251");
    snprintf(b.vendor, sizeof b.vendor, "HIKVISION");
    disc_merge(&b, &a);
    CHECK(b.protos == (DISC_ONVIF | DISC_SADP) && b.sdk_port == 8000 && b.http_port == 80, "merged %u %d",
          b.protos, b.sdk_port);

    /* The camera it adds as. */
    cam_addr_t c;
    CHECK(disc_addr(&a, DISC_SADP, "", "pw", &c) == 0 && cam_is(&c, "hikvision") && c.port == 554 &&
          c.channel == 0 && !strcmp(c.user, "admin") && !strcmp(c.password, "pw") && c.snapshot_port == 0,
          "addr %s port %d snap %d", c.protocol, c.port, c.snapshot_port);
    disc_device_t nvr;
    hik_sadp_parse(newer, sizeof newer - 1, &nvr);
    CHECK(disc_addr(&nvr, DISC_SADP, "admin", "x", &c) == 0 && c.snapshot_port == 8080, "its HTTP port %d",
          c.snapshot_port);
}

/* ---- the address ------------------------------------------------------------------------ */

static void test_addr(void)
{
    cam_addr_t a = cam_url("hikvision://admin:p%40ss@10.0.0.5/?ch=3&stream=sub");
    CHECK(cam_is(&a, "hikvision") && !strcmp(a.host, "10.0.0.5") && a.channel == 3 && cam_stream_sub(&a) &&
          !strcmp(a.password, "p%40ss"), "from url %s ch %d", a.protocol, a.channel);
    CHECK(cam_protocol_known("hikvision") && cam_default_port("hikvision") == 554 && cam_port(&a) == 554, "port");
    char s[256];
    a = cam_url("hikvision://u:p@cam.lan:10554/?ch=1");
    cam_addr_str(&a, s, sizeof s);
    CHECK(!strcmp(s, "hikvision://cam.lan:10554/?ch=1&stream=main"), "str %s", s);
    cam_addr_t sub;
    CHECK(cam_addr_sub(&a, &sub) == 0 && cam_stream_sub(&sub) && sub.channel == 1, "its sub-stream derived");
    a = cam_url("hikvision://u:p@cam.lan/?ch=0&stream=sub");
    CHECK(cam_addr_sub(&a, &sub) < 0, "no sub-stream of a sub-stream");

    char p[64];
    hik_rtsp_path(0, 0, p, sizeof p);
    CHECK(!strcmp(p, "/Streaming/Channels/101"), "%s", p);
    hik_rtsp_path(15, 1, p, sizeof p);
    CHECK(!strcmp(p, "/Streaming/Channels/1602"), "%s", p);
    hik_keyframe_path(1, 1, s, sizeof s);
    CHECK(!strcmp(s, "/ISAPI/Streaming/channels/202/requestKeyFrame"), "%s", s);
    hik_snapshot_url("10.0.0.5", 80, 0, 0, s, sizeof s);
    CHECK(!strcmp(s, "http://10.0.0.5/ISAPI/Streaming/channels/101/picture"), "%s", s);
    hik_snapshot_url("fe80::1", 8080, 2, 0, s, sizeof s);
    CHECK(!strcmp(s, "http://[fe80::1]:8080/ISAPI/Streaming/channels/301/picture"), "%s", s);

    /* A source of it is made (the RTSP driver under it, nothing opened). */
    a = cam_url("hikvision://admin:x@127.0.0.1/?ch=0");
    source_t *src = source_create(&a, 0);
    CHECK(src && !strcmp(src->ops->scheme, "hikvision") && cam_is(&src->addr, "hikvision"), "source");
    if (src) source_destroy(src);
}

/* ---- ISAPI documents --------------------------------------------------------------------- */

static void test_docs(void)
{
    static const char info[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<DeviceInfo version=\"2.0\" "
        "xmlns=\"http://www.hikvision.com/ver20/XMLSchema\">\n<deviceName>Gate</deviceName>\n<deviceID>x</deviceID>\n"
        "<model>DS-2CD2143G0-I</model>\n<serialNumber>DS-2CD2143G0-I20190101AAWRD1234567</serialNumber>\n"
        "<macAddress>a4:14:37:12:34:56</macAddress>\n<firmwareVersion>V5.5.82</firmwareVersion>\n"
        "<firmwareReleasedDate>build 190909</firmwareReleasedDate>\n<deviceType>IPCamera</deviceType>\n</DeviceInfo>";
    hik_devinfo_t d;
    CHECK(hik_devinfo_parse(info, sizeof info - 1, &d) == 0 && !strcmp(d.name, "Gate") &&
          !strcmp(d.model, "DS-2CD2143G0-I") && !strcmp(d.mac, "a4:14:37:12:34:56") &&
          !strcmp(d.firmware, "V5.5.82 build 190909") && !strcmp(d.type, "IPCamera"),
          "devinfo %s %s %s %s", d.name, d.model, d.firmware, d.type);
    CHECK(hik_devinfo_parse("<x/>", 4, &d) < 0, "not one");

    static const char proxy[] =
        "<InputProxyChannelList version=\"2.0\"><InputProxyChannel version=\"2.0\"><id>1</id><name>Door</name>"
        "<sourceInputPortDescriptor><ipAddress>192.168.254.2</ipAddress></sourceInputPortDescriptor>"
        "</InputProxyChannel><InputProxyChannel><id>3</id><name>Yard &amp; gate</name></InputProxyChannel>"
        "</InputProxyChannelList>";
    int ids[8];
    char names[8][32];
    int n = hik_channels_parse(proxy, sizeof proxy - 1, ids, names, 8);
    CHECK(n == 2 && ids[0] == 1 && !strcmp(names[0], "Door") && ids[1] == 3 && !strcmp(names[1], "Yard & gate"),
          "channels %d %s %s", n, names[0], n > 1 ? names[1] : "");
    static const char vin[] = "<VideoInputChannelList><VideoInputChannel><id>1</id><name>Camera 01</name>"
                              "</VideoInputChannel></VideoInputChannelList>";
    n = hik_channels_parse(vin, sizeof vin - 1, ids, names, 8);
    CHECK(n == 1 && !strcmp(names[0], "Camera 01"), "video inputs %d", n);
    CHECK(hik_channels_parse("<a/>", 4, ids, names, 8) < 0, "neither list");

    static const char st[] = "<ResponseStatus version=\"2.0\"><requestURL>/ISAPI/x</requestURL><statusCode>4"
                             "</statusCode><statusString>Invalid Operation</statusString><subStatusCode>notSupport"
                             "</subStatusCode></ResponseStatus>";
    int code;
    char sub[32];
    CHECK(hik_status_parse(st, sizeof st - 1, &code, sub, sizeof sub) == 0 && code == 4 && !strcmp(sub, "notSupport"),
          "status %d %s", code, sub);

    static const char lock[] = "<userCheck><statusValue>401</statusValue><statusString>Unauthorized</statusString>"
                               "<lockStatus>lock</lockStatus><unlockTime>1795</unlockTime><retryLoginTime>0"
                               "</retryLoginTime></userCheck>";
    int locked, unlock_s, retries;
    CHECK(hik_lock_parse(lock, sizeof lock - 1, &locked, &unlock_s, &retries) == 0 && locked && unlock_s == 1795 &&
          retries == 0, "lock %d %d %d", locked, unlock_s, retries);
    static const char unlocked[] = "<userCheck><statusValue>401</statusValue><lockStatus>unlock</lockStatus>"
                                   "<retryLoginTime>4</retryLoginTime></userCheck>";
    CHECK(hik_lock_parse(unlocked, sizeof unlocked - 1, &locked, &unlock_s, &retries) == 0 && !locked && retries == 4,
          "unlocked %d %d", locked, retries);
}

/* ---- events ------------------------------------------------------------------------------- */

#define ALERT(type, state, chtag, extra)                                                             \
    "<EventNotificationAlert version=\"2.0\" xmlns=\"http://www.hikvision.com/ver20/XMLSchema\">\r\n" \
    "<ipAddress>10.0.0.5</ipAddress>\r\n<portNo>80</portNo>\r\n<protocol>HTTP</protocol>\r\n"          \
    chtag "<dateTime>2026-12-04T20:01:02+08:00</dateTime>\r\n<activePostCount>1</activePostCount>\r\n"  \
    "<eventType>" type "</eventType>\r\n<eventState>" state "</eventState>\r\n"                        \
    "<eventDescription>" type " alarm</eventDescription>\r\n" extra "</EventNotificationAlert>\r\n"

static const char k_vmd[] = ALERT("VMD", "active", "<channelID>1</channelID>\r\n", "");
static const char k_beat[] = ALERT("videoloss", "inactive", "", "");
static const char k_io[] = ALERT("IO", "active", "<inputIOPortID>1</inputIOPortID>\r\n", "");
static const char k_line[] = ALERT("linedetection", "active", "<dynChannelID>4</dynChannelID>\r\n",
                                   "<DetectionRegionList><DetectionRegionEntry><regionID>1</regionID>"
                                   "</DetectionRegionEntry></DetectionRegionList>\r\n");
static const char k_odd[] = ALERT("somethingNew", "active", "<channelID>1</channelID>\r\n", "");

static void test_alerts(void)
{
    hik_alert_t a;
    CHECK(hik_alert_parse(k_vmd, sizeof k_vmd - 1, &a) == 0 && !strcmp(a.type, "VMD") && a.what == CAM_EV_START &&
          a.channel == 1 && a.types == CH_EV_MOTION && !a.heartbeat, "VMD %s %d %d %u", a.type, a.what, a.channel,
          a.types);
    CHECK(hik_alert_parse(k_beat, sizeof k_beat - 1, &a) == 0 && a.heartbeat && a.what == CAM_EV_STOP, "heartbeat");
    CHECK(hik_alert_parse(k_io, sizeof k_io - 1, &a) == 0 && a.types == CH_EV_ALARM_IN && a.channel == 1, "IO %d",
          a.channel);
    CHECK(hik_alert_parse(k_line, sizeof k_line - 1, &a) == 0 && a.types == CH_EV_LINE && a.channel == 4,
          "line %u %d", a.types, a.channel);
    CHECK(hik_alert_parse(k_odd, sizeof k_odd - 1, &a) == 0 && a.types == 0, "an unknown type: nothing");
    CHECK(hik_event_type("tamperdetection") == CH_EV_TAMPER && hik_event_type("FIELDDETECTION") == CH_EV_INTRUSION &&
          hik_event_type("videoloss") == CH_EV_VIDEO_LOSS && hik_event_type("") == 0, "types");

    /* The alert stream as a camera sends it: multipart, each part one
     * alert, a heartbeat between; split at every byte. */
    char stream[4096];
    int sl = snprintf(stream, sizeof stream,
                      "--boundary\r\nContent-Type: application/xml; charset=\"UTF-8\"\r\nContent-Length: %zu\r\n\r\n"
                      "%s\r\n--boundary\r\nContent-Type: application/xml; charset=\"UTF-8\"\r\n\r\n%s\r\n"
                      "--boundary\r\nContent-Type: application/xml\r\n\r\n%s\r\n--boundary\r\n",
                      sizeof k_vmd - 1, k_vmd, k_beat, k_line);
    for (int cut = 1; cut < sl; cut += 1) {
        char buf[4096];
        size_t len = 0, pos = 0, s, e;
        int got = 0, types[3] = { 0 };
        for (int part = 0; part < 2; ++part) {
            size_t from = part ? (size_t)cut : 0, to = part ? (size_t)sl : (size_t)cut;
            memcpy(buf + len, stream + from, to - from);
            len += to - from;
            while (hik_alert_next(buf, len, &pos, &s, &e) == 1) {
                hik_alert_t x;
                if (hik_alert_parse(buf + s, e - s, &x) == 0 && got < 3) types[got] = (int)x.types | (x.heartbeat << 16);
                ++got;
            }
            memmove(buf, buf + pos, len - pos);
            len -= pos;
            pos = 0;
        }
        if (got != 3 || types[0] != CH_EV_MOTION || types[1] != ((int)CH_EV_VIDEO_LOSS | 1 << 16) ||
            types[2] != CH_EV_LINE) {
            CHECK(0, "cut at %d: %d alerts", cut, got);
            break;
        }
    }
    ++g_checks;
}

/* ---- PTZ and time ------------------------------------------------------------------------- */

static void test_ptz_time(void)
{
    char b[512];
    CHECK(hik_ptz_data(b, sizeof b, 60, -150, 0) &&
          strstr(b, "<PTZData><pan>60</pan><tilt>-100</tilt><zoom>0</zoom></PTZData>"), "ptz %s", b);
    CHECK(hik_ptz_preset_xml(b, sizeof b, 7, "Gate <1>") && strstr(b, "<id>7</id><presetName>Gate &lt;1&gt;"),
          "preset %s", b);
    static const char list[] =
        "<PTZPresetList version=\"2.0\"><PTZPreset><enabled>true</enabled><id>1</id><presetName>Door</presetName>"
        "</PTZPreset><PTZPreset><enabled>false</enabled><id>2</id><presetName>preset 2</presetName></PTZPreset>"
        "<PTZPreset><id>33</id><presetName>Patrol start</presetName></PTZPreset></PTZPresetList>";
    hik_preset_t p[8];
    int n = hik_presets_parse(list, sizeof list - 1, p, 8);
    CHECK(n == 2 && p[0].id == 1 && !strcmp(p[0].name, "Door") && p[1].id == 33, "presets %d", n);

    long east;
    CHECK(hik_tz_offset("CST-8:00:00", &east) == 0 && east == 8 * 3600, "CST-8 %ld", east);
    CHECK(hik_tz_offset("UTC+05:30:00", &east) == 0 && east == -(5 * 3600 + 1800), "UTC+5:30 %ld", east);
    CHECK(hik_tz_offset("GMT0", &east) == 0 && east == 0 && hik_tz_offset("+8", &east) < 0, "GMT0, bad");
    /* 2026-12-04 12:00:00 UTC in CST-8: 20:00 local; the zone kept as it was. */
    CHECK(hik_time_xml(b, sizeof b, 1796385600, "CST-8:00:00") &&
          strstr(b, "<localTime>2026-12-04T20:00:00</localTime><timeZone>CST-8:00:00</timeZone>"), "time %s", b);
    CHECK(hik_time_xml(b, sizeof b, 1796385600, "") && strstr(b, "T12:00:00</localTime><timeZone>UTC+00:00:00"),
          "no zone %s", b);
}

/* ---- the HTTP client against a device ----------------------------------------------------- */

typedef struct {
    int lfd, port;
    int mode;                       /* 0 digest GET, 1 locked, 2 notSupport, 3 alert stream, 4 Basic only */
    int conns;
    int bad_auth;                   /* an Authorization that did not check */
    int basic;                      /* a Basic Authorization came */
    char nc[16];                    /* the last Digest answer's nonce count */
    char last_auth[512];
} fakedev_t;

static void field(const char *h, const char *k, char *out, size_t cap)
{
    out[0] = 0;
    const char *p = strstr(h, k);
    if (!p) return;
    p += strlen(k);
    if (*p == '"') ++p;
    size_t n = strcspn(p, "\",\r\n");
    if (n >= cap) n = cap - 1;
    memcpy(out, p, n);
    out[n] = 0;
}

/* The Digest response for admin:secret as the device checks it. */
static int auth_ok(const char *req, const char *method)
{
    const char *az = strcasestr(req, "\nAuthorization: Digest ");
    if (!az) return 0;
    char user[32], realm[64], nonce[64], uri[128], resp[40], cnonce[40], nc[16], ha1[33], ha2[33], want[33], buf[512];
    field(az, "username=", user, sizeof user);
    field(az, "realm=", realm, sizeof realm);
    field(az, "nonce=", nonce, sizeof nonce);
    field(az, "uri=", uri, sizeof uri);
    field(az, "response=", resp, sizeof resp);
    field(az, "cnonce=", cnonce, sizeof cnonce);
    field(az, "nc=", nc, sizeof nc);
    snprintf(buf, sizeof buf, "%s:%s:%s", user, realm, "secret");
    md5_hex(buf, strlen(buf), ha1);
    snprintf(buf, sizeof buf, "%s:%s", method, uri);
    md5_hex(buf, strlen(buf), ha2);
    snprintf(buf, sizeof buf, "%s:%s:%s:%s:auth:%s", ha1, nonce, nc, cnonce, ha2);
    md5_hex(buf, strlen(buf), want);
    return !strcmp(user, "admin") && !strcmp(realm, "IP Camera(12345)") && !strcmp(nonce, "4e6f6e6365") &&
           !strcmp(resp, want);
}

static void send_all(int fd, const char *s) { (void)!write(fd, s, strlen(s)); }

static void *dev_main(void *arg)
{
    fakedev_t *d = arg;
    for (;;) {
        int fd = accept(d->lfd, NULL, NULL);
        if (fd < 0) return NULL;
        ++d->conns;
        char req[4096];
        size_t n = 0;
        while (n < sizeof req - 1) {
            ssize_t k = read(fd, req + n, sizeof req - 1 - n);
            if (k <= 0) break;
            n += (size_t)k;
            req[n] = 0;
            if (strstr(req, "\r\n\r\n")) break;
        }
        req[n] = 0;
        char method[8] = "";
        sscanf(req, "%7s", method);
        if (strcasestr(req, "\nAuthorization: Basic")) ++d->basic;
        const char *dz = strcasestr(req, "\nAuthorization: Digest ");
        if (dz) field(dz, "nc=", d->nc, sizeof d->nc);
        if (d->mode == 4) {
            send_all(fd, "HTTP/1.1 401 Unauthorized\r\nWWW-Authenticate: Basic realm=\"IP Camera\"\r\n"
                         "Content-Length: 0\r\n\r\n");
        } else if (!strstr(req, "Authorization:")) {
            send_all(fd, "HTTP/1.1 401 Unauthorized\r\nWWW-Authenticate: Digest qop=\"auth\", realm=\"IP Camera(12345)\", "
                         "nonce=\"4e6f6e6365\", stale=\"FALSE\"\r\nContent-Length: 0\r\n\r\n");
        } else if (!auth_ok(req, method) || d->mode == 1) {
            if (!auth_ok(req, method)) ++d->bad_auth;
            static const char lock[] = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><userCheck><statusValue>401"
                                       "</statusValue><lockStatus>lock</lockStatus><unlockTime>600</unlockTime>"
                                       "<retryLoginTime>0</retryLoginTime></userCheck>";
            char h[256];
            snprintf(h, sizeof h, "HTTP/1.1 401 Unauthorized\r\nWWW-Authenticate: Digest qop=\"auth\", "
                                  "realm=\"IP Camera(12345)\", nonce=\"4e6f6e6365\"\r\nContent-Length: %zu\r\n\r\n",
                     d->mode == 1 ? sizeof lock - 1 : (size_t)0);
            send_all(fd, h);
            if (d->mode == 1) send_all(fd, lock);
        } else if (d->mode == 2) {
            static const char ns[] = "<ResponseStatus><statusCode>4</statusCode><subStatusCode>notSupport"
                                     "</subStatusCode></ResponseStatus>";
            char h[160];
            snprintf(h, sizeof h, "HTTP/1.1 403 Forbidden\r\nContent-Length: %zu\r\n\r\n", sizeof ns - 1);
            send_all(fd, h);
            send_all(fd, ns);
        } else if (d->mode == 3) {
            /* Chunked multipart, the alerts in chunks that cut them. */
            send_all(fd, "HTTP/1.1 200 OK\r\nContent-Type: multipart/mixed; boundary=boundary\r\n"
                         "Transfer-Encoding: chunked\r\n\r\n");
            char body[4096];
            int bl = snprintf(body, sizeof body, "--boundary\r\nContent-Type: application/xml\r\n\r\n%s\r\n"
                                                 "--boundary\r\nContent-Type: application/xml\r\n\r\n%s\r\n"
                                                 "--boundary\r\nContent-Type: application/xml\r\n\r\n%s\r\n",
                              k_vmd, k_beat, k_line);
            for (int off = 0; off < bl; off += 97) {
                int len = bl - off < 97 ? bl - off : 97;
                char h[16];
                snprintf(h, sizeof h, "%x\r\n", len);
                send_all(fd, h);
                (void)!write(fd, body + off, (size_t)len);
                send_all(fd, "\r\n");
                usleep(2000);
            }
            send_all(fd, "0\r\n\r\n");
        } else {
            static const char ok[] = "<DeviceInfo><model>DS-2CD2143G0-I</model></DeviceInfo>";
            char h[160];
            snprintf(h, sizeof h, "HTTP/1.1 200 OK\r\nContent-Type: application/xml\r\nContent-Length: %zu\r\n\r\n",
                     sizeof ok - 1);
            send_all(fd, h);
            send_all(fd, ok);
        }
        close(fd);
    }
}

static int dev_start(fakedev_t *d, pthread_t *th)
{
    memset(d, 0, sizeof *d);
    d->lfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t al = sizeof a;
    if (bind(d->lfd, (struct sockaddr *)&a, sizeof a) < 0 || listen(d->lfd, 8) < 0 ||
        getsockname(d->lfd, (struct sockaddr *)&a, &al) < 0)
        return -1;
    d->port = ntohs(a.sin_port);
    return pthread_create(th, NULL, dev_main, d);
}

typedef struct {
    int n;
    unsigned types[8];
    int beats;
} got_t;

static int on_alert(void *u, const char *xml, size_t len)
{
    got_t *g = u;
    hik_alert_t a;
    if (hik_alert_parse(xml, len, &a) < 0) return 0;
    if (a.heartbeat) ++g->beats;
    else if (g->n < 8) g->types[g->n++] = a.types;
    return 0;
}

static void test_client(void)
{
    fakedev_t d;
    pthread_t th;
    if (dev_start(&d, &th) != 0) {
        CHECK(0, "no local device");
        return;
    }
    char url[96];
    snprintf(url, sizeof url, "hikvision://admin:secret@127.0.0.1/?ch=0");
    cam_addr_t a = cam_url(url);
    a.snapshot_port = d.port;
    hik_conn_t c;
    CHECK(hik_conn_init(&c, &a, NULL) == 0 && c.port == d.port, "conn");
    snap_jpeg_t out;
    int st;
    char err[160];
    hik_rc_t rc = hik_request(&c, "GET", "/ISAPI/System/deviceInfo", NULL, 3000, &out, &st, err, sizeof err);
    CHECK(rc == HIK_OK && st == 200 && out.len && strstr((char *)out.p, "DS-2CD2143G0-I"), "digest GET: %d %d %s",
          rc, st, err);
    CHECK(d.bad_auth == 0, "the Digest answer checked");
    snap_jpeg_free(&out);
    /* The challenge kept: the next request logs in at once. */
    int before = d.conns;
    rc = hik_request(&c, "PUT", "/ISAPI/PTZCtrl/channels/1/continuous", "<PTZData/>", 3000, &out, &st, err,
                     sizeof err);
    CHECK(rc == HIK_OK && d.conns == before + 1, "one connection with the kept challenge: %d", d.conns - before);
    CHECK(!strcmp(d.nc, "00000002"), "the nonce counted on for the second request (nc=%s)", d.nc);
    snap_jpeg_free(&out);

    /* A Basic challenge (forgeable on plain HTTP): no password sent. */
    hik_conn_t bc = c;
    bc.www[0] = 0;
    d.mode = 4;
    rc = hik_request(&bc, "GET", "/ISAPI/System/deviceInfo", NULL, 3000, &out, &st, err, sizeof err);
    CHECK(rc == HIK_EAUTH && d.basic == 0 && strstr(err, "Basic"), "Basic only: refused, nothing sent (%d, %d, %s)",
          rc, d.basic, err);
    snap_jpeg_free(&out);
    d.mode = 0;

    hik_conn_t w = c;
    snprintf(w.pass, sizeof w.pass, "wrong");
    w.www[0] = 0;
    rc = hik_request(&w, "GET", "/ISAPI/System/deviceInfo", NULL, 3000, &out, &st, err, sizeof err);
    CHECK(rc == HIK_EAUTH && st == 401, "a wrong password: %d %s", rc, err);
    snap_jpeg_free(&out);

    d.mode = 1;
    rc = hik_request(&c, "GET", "/ISAPI/System/deviceInfo", NULL, 3000, &out, &st, err, sizeof err);
    CHECK(rc == HIK_ELOCKED && strstr(err, "600 s"), "locked: %d %s", rc, err);
    snap_jpeg_free(&out);

    d.mode = 2;
    rc = hik_request(&c, "GET", "/ISAPI/PTZCtrl/channels/1/capabilities", NULL, 3000, &out, &st, err, sizeof err);
    CHECK(rc == HIK_ENOTSUP, "notSupport: %d %s", rc, err);
    snap_jpeg_free(&out);

    d.mode = 3;
    got_t g = { 0 };
    rc = hik_alert_stream(&c, 5000, on_alert, &g, err, sizeof err);
    CHECK(rc == HIK_OK && g.n == 2 && g.types[0] == CH_EV_MOTION && g.types[1] == CH_EV_LINE && g.beats == 1,
          "alert stream: rc %d, %d alerts, %d beats (%s)", rc, g.n, g.beats, err);

    hik_conn_wipe(&c);
    shutdown(d.lfd, SHUT_RDWR);
    close(d.lfd);
    pthread_join(th, NULL);
}

int main(void)
{
    test_sadp();
    test_addr();
    test_docs();
    test_alerts();
    test_ptz_time();
    test_client();
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
