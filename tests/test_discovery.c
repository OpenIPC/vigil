/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_discovery.c — the discovery parsers and helpers (disc_proto.h,
 * disc_ops.h, discovery.h). The parsers read untrusted datagrams, so
 * besides the good cases every reply is also fed truncated at every
 * length and with random bytes changed; run under ASan/UBSan to see the
 * reads stay in bounds. ONVIF replies in data/discovery are real devices'
 * (an OpenIPC camera, a Xiongmai camera), addresses and MACs changed. */
#define _DEFAULT_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cam_url.h"
#include "cJSON.h"
#include "disc_ops.h"
#include "disc_proto.h"
#include "discovery.h"
#include "hal_capture.h"
#include "md5.h"
#include "sha1.h"

static int g_fail, g_checks;
#define CHECK(cond, ...) do { ++g_checks; if (!(cond)) { ++g_fail; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static const char *g_data;

/* The configuration's URL check can create a capture: source; no HAL here. */
int hal_cap_start(int in, int ch, hal_cap_cb cb, void *user) { (void)in; (void)ch; (void)cb; (void)user; return -1; }
void hal_cap_stop(int in) { (void)in; }
int  hal_cap_sub_start(int in, hal_cap_cb cb, void *user) { (void)in; (void)cb; (void)user; return -1; }
void hal_cap_sub_stop(int in) { (void)in; }
int  hal_cap_force_idr(int in, int sub) { (void)in; (void)sub; return -1; }
void hal_cap_status(int in, hal_cap_status_t *st) { (void)in; *st = (hal_cap_status_t){ 0 }; }

static char *load(const char *name, size_t *len)
{
    char path[512];
    snprintf(path, sizeof path, "%s/discovery/%s", g_data, name);
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "cannot open %s\n", path); exit(1); }
    fseek(f, 0, SEEK_END);
    *len = (size_t)ftell(f);
    rewind(f);
    char *b = malloc(*len + 1);
    if (fread(b, 1, *len, f) != *len) exit(1);
    b[*len] = 0;
    fclose(f);
    return b;
}

static uint32_t g_rng = 12345;
static uint32_t rnd(void)
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}

typedef int (*parse_fn)(const uint8_t *, size_t, disc_device_t *);
static int onvif_bytes(const uint8_t *p, size_t n, disc_device_t *d) { return disc_onvif_parse((const char *)p, n, d); }

/* Truncated at every length, then mutated: never out of bounds (ASan),
 * and what parses has printable, terminated fields. Each truncation is
 * its own allocation, so a read past it is caught. */
static void hammer(parse_fn fn, const uint8_t *pkt, size_t len, const char *what)
{
    int odd = 0;
    for (size_t n = 0; n <= len; ++n) {
        uint8_t *b = malloc(n ? n : 1);
        memcpy(b, pkt, n);
        disc_device_t d;
        if (fn(b, n, &d) == 0 && (strlen(d.ip) >= sizeof d.ip || strlen(d.name) >= sizeof d.name)) ++odd;
        free(b);
    }
    for (int k = 0; k < 3000; ++k) {
        uint8_t *b = malloc(len);
        memcpy(b, pkt, len);
        int edits = 1 + (int)(rnd() % 8);
        for (int e = 0; e < edits; ++e) {
            size_t at = rnd() % len;
            switch (rnd() % 4) {
            case 0: b[at] = (uint8_t)rnd(); break;
            case 1: b[at] = 0; break;
            case 2: b[at] = (uint8_t)"<>\"&:{}[],0xFF\\"[rnd() % 15]; break;
            default: b[at] ^= 0x80; break;
            }
        }
        size_t n = rnd() % 4 ? len : rnd() % (len + 1);
        disc_device_t d;
        if (fn(b, n, &d) == 0) {
            for (const char *p = d.name; *p; ++p) odd += (unsigned char)*p < 0x20;
            for (const char *p = d.model; *p; ++p) odd += (unsigned char)*p < 0x20;
            uint32_t v;
            odd += disc_ip_parse(d.ip, &v) != 0;
        }
        free(b);
    }
    CHECK(!odd, "%s: %d parses with bad fields", what, odd);
}

/* ---- NETIP --------------------------------------------------------------- */

static const char NETCOMMON[] =
    "{ \"NetWork.NetCommon\" : { \"BuildDate\" : \"2020-04-10 10:32:56\", \"ChannelNum\" : 1, "
    "\"DeviceType\" : 1, \"GateWay\" : \"0x0101A8C0\", \"HostIP\" : \"0x0A01A8C0\", \"HostName\" : \"LocalHost\", "
    "\"HttpPort\" : 80, \"MAC\" : \"00:12:31:4F:2A:10\", \"MaxBps\" : 0, \"MonMode\" : \"TCP\", "
    "\"SN\" : \"abcdef0123456789\", \"SSLPort\" : 8443, \"Submask\" : \"0x00FFFFFF\", \"TCPMaxConn\" : 10, "
    "\"TCPPort\" : 34567, \"TransferPlan\" : \"Quality\", \"UDPPort\" : 34568, \"UseHSDownLoad\" : false, "
    "\"Version\" : \"V4.02.R11.00000117.10001.131900.00000\" }, \"Ret\" : 100, \"SessionID\" : \"0x00000000\" }";

static const char NETCOMMON_PID[] =
    "{ \"NetWork.NetCommon\" : { \"BuildDate\" : \"2023-08-14 15:21:09\", \"ChannelNum\" : 1, "
    "\"DeviceType\" : 0, \"GateWay\" : \"0x0101A8C0\", \"HostIP\" : \"0x0B01A8C0\", \"HostName\" : \"LocalHost\", "
    "\"HttpPort\" : 80, \"MAC\" : \"00:12:31:4f:2a:11\", \"MaxBps\" : 0, \"MonMode\" : \"TCP\", "
    "\"NetConnectState\" : 0, \"OtherFunction\" : \"D=2023-08-14 15:21:09 V=0123456789abcde\", "
    "\"Pid\" : \"ABCDEFGHIJKLMNOP\", \"SN\" : \"0123456789abcdef\", \"SSLPort\" : 8443, \"Submask\" : \"0x00FFFFFF\", "
    "\"TCPMaxConn\" : 10, \"TCPPort\" : 34567, \"TransferPlan\" : \"Quality\", \"UDPPort\" : 34568, "
    "\"UseHSDownLoad\" : false, \"Version\" : \"V5.00.R02.000529B9.10010.346732.S.000000\" }, "
    "\"Ret\" : 100, \"SessionID\" : \"0x00000000\" }";

static size_t netip_pkt(uint8_t *buf, int msgid, const char *json, int lie)
{
    size_t jl = strlen(json);
    memset(buf, 0, 20);
    buf[0] = 0xff;
    buf[1] = 1;
    buf[14] = msgid & 0xff;
    buf[15] = msgid >> 8;
    uint32_t l = (uint32_t)jl + 2 + (uint32_t)lie;
    buf[16] = l; buf[17] = l >> 8; buf[18] = l >> 16; buf[19] = l >> 24;
    memcpy(buf + 20, json, jl);
    buf[20 + jl] = '\n';
    buf[21 + jl] = 0;
    return jl + 22;
}

static void test_netip(void)
{
    char s[32];
    CHECK(disc_netip_hexip("0x0A01A8C0", s, sizeof s) == 0 && !strcmp(s, "192.168.1.10"), "hexip %s", s);
    CHECK(disc_netip_hexip("0x00FFFFFF", s, sizeof s) == 0 && !strcmp(s, "255.255.255.0"), "mask %s", s);
    CHECK(disc_netip_iphex("192.168.1.10", s, sizeof s) == 0 && !strcmp(s, "0x0A01A8C0"), "iphex %s", s);
    CHECK(disc_netip_hexip("0x1234567890", s, sizeof s) < 0, "too long hex");
    CHECK(disc_netip_hexip("192.168.1.1", s, sizeof s) < 0 && disc_netip_hexip("0x", s, sizeof s) < 0 &&
          disc_netip_hexip("0xZZ", s, sizeof s) < 0, "not hex");

    uint8_t buf[4096];
    size_t n = disc_netip_search(buf, sizeof buf);
    CHECK(n == 20 && buf[0] == 0xff && (buf[14] | buf[15] << 8) == 1530, "search");
    disc_device_t d;
    CHECK(disc_netip_parse(buf, n, &d) < 0, "our own search heard back");

    n = netip_pkt(buf, 1531, NETCOMMON, 0);
    CHECK(disc_netip_parse(buf, n, &d) == 0, "NetCommon parses");
    CHECK(!strcmp(d.ip, "192.168.1.10") && !strcmp(d.mask, "255.255.255.0") && !strcmp(d.gateway, "192.168.1.1"),
          "addresses %s %s %s", d.ip, d.mask, d.gateway);
    CHECK(!strcmp(d.mac, "00:12:31:4f:2a:10") && d.netip_port == 34567 && d.http_port == 80 && d.channels == 1,
          "mac %s port %d", d.mac, d.netip_port);
    /* The model: the version's first 18 bytes (board ID included),
     * not DeviceType's kind; the version stays whole. */
    CHECK(!strcmp(d.serial, "abcdef0123456789") && !strcmp(d.model, "V4.02.R11.00000117") &&
          !strcmp(d.version, "V4.02.R11.00000117.10001.131900.00000") && d.protos == DISC_NETIP,
          "sn %s model %s version %s", d.serial, d.model, d.version);
    hammer(disc_netip_parse, buf, n, "netip");

    /* The header's length larger than what arrived: bounded by the datagram. */
    n = netip_pkt(buf, 1531, NETCOMMON, 100000);
    CHECK(disc_netip_parse(buf, n, &d) == 0, "length beyond the datagram");
    /* Without "\n\0", as some firmwares send it. */
    n = netip_pkt(buf, 1531, NETCOMMON, -2) - 2;
    CHECK(disc_netip_parse(buf, n, &d) == 0, "no trailing newline");
    static const char *bad[] = {
        "{\"NetWork.NetCommon\":[1,2]}",
        "{\"NetWork.NetCommon\":{\"HostIP\":17}}",
        "{\"NetWork.NetCommon\":{\"HostIP\":\"10.0.0.1\"}}",
        "{\"Ret\":100}",
        "[]", "", "nul\x01l",
        "{\"NetWork.NetCommon\":{\"HostIP\":\"0x0A01A8C0\"",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        n = netip_pkt(buf, 1531, bad[i], 0);
        CHECK(disc_netip_parse(buf, n, &d) < 0, "bad NetCommon %zu", i);
    }
    /* A current XM camera's answer (the keys and their order as its
     * firmware writes them): DeviceType 0 and a Pid; the model is still
     * the version's first 18 bytes. */
    n = netip_pkt(buf, 1531, NETCOMMON_PID, 0);
    CHECK(disc_netip_parse(buf, n, &d) == 0 && !strcmp(d.model, "V5.00.R02.000529B9") &&
          !strcmp(d.version, "V5.00.R02.000529B9.10010.346732.S.000000") && !strcmp(d.vendor, "Xiongmai"),
          "XM with Pid: model %s version %s", d.model, d.version);
    /* No version: DeviceType's kind, as before; a short version whole. */
    n = netip_pkt(buf, 1531, "{\"NetWork.NetCommon\":{\"HostIP\":\"0x0A01A8C0\",\"DeviceType\":2,\"Version\":\"\"}}", 0);
    CHECK(disc_netip_parse(buf, n, &d) == 0 && !strcmp(d.model, "DVR") && !d.version[0], "no version: %s", d.model);
    /* A version of spaces and control characters only: DeviceType's kind. */
    n = netip_pkt(buf, 1531, "{\"NetWork.NetCommon\":{\"HostIP\":\"0x0A01A8C0\",\"DeviceType\":3,\"Version\":\" \\u0001 \"}}", 0);
    CHECK(disc_netip_parse(buf, n, &d) == 0 && !strcmp(d.model, "NVR"), "blank version: %s", d.model);
    /* A control character, then padding longer than the model: the version's text all the same. */
    n = netip_pkt(buf, 1531, "{\"NetWork.NetCommon\":{\"HostIP\":\"0x0A01A8C0\",\"DeviceType\":3,"
                             "\"Version\":\"\\u0001                    V5.00.R02.000529B9.1\"}}", 0);
    CHECK(disc_netip_parse(buf, n, &d) == 0 && !strcmp(d.model, "V5.00.R02.000529B9"), "padded version: %s", d.model);
    n = netip_pkt(buf, 1531, "{\"NetWork.NetCommon\":{\"HostIP\":\"0x0A01A8C0\",\"DeviceType\":1,\"Version\":\"V1.2\"}}", 0);
    CHECK(disc_netip_parse(buf, n, &d) == 0 && !strcmp(d.model, "V1.2"), "short version: %s", d.model);
    /* Cut on a character: a two-byte one ending on the 18th byte stays,
     * one across it is left out. */
    n = netip_pkt(buf, 1531, "{\"NetWork.NetCommon\":{\"HostIP\":\"0x0A01A8C0\",\"Version\":\"V5.00.R02.000529\u00e9B9.1\"}}", 0);
    CHECK(disc_netip_parse(buf, n, &d) == 0 && !strcmp(d.model, "V5.00.R02.000529\xc3\xa9"), "utf-8 cut: %s", d.model);
    n = netip_pkt(buf, 1531, "{\"NetWork.NetCommon\":{\"HostIP\":\"0x0A01A8C0\",\"Version\":\"V5.00.R02.0005298\u00e9.1\"}}", 0);
    CHECK(disc_netip_parse(buf, n, &d) == 0 && !strcmp(d.model, "V5.00.R02.0005298"), "utf-8 cut mid: %s", d.model);

    /* Odd types where numbers and strings go; a duplicate key. */
    n = netip_pkt(buf, 1531, "{\"NetWork.NetCommon\":{\"HostIP\":\"0x0A01A8C0\",\"HostIP\":\"0x0B01A8C0\","
                             "\"TCPPort\":\"x\",\"HttpPort\":1e300,\"MAC\":5,\"HostName\":\"a\\u0001b\","
                             "\"DeviceType\":\"NVR-16\",\"ChannelNum\":-4}}", 0);
    CHECK(disc_netip_parse(buf, n, &d) == 0 && d.netip_port == 34567 && d.http_port == 80 && !d.mac[0] &&
          !strcmp(d.name, "ab") && !strcmp(d.model, "NVR-16") && d.channels == 0,
          "odd types: port %d http %d name %s", d.netip_port, d.http_port, d.name);
    /* A huge body is not parsed at all. */
    char *big = malloc(40000);
    memset(big, ' ', 39999);
    big[0] = '{';
    big[39998] = '}';
    big[39999] = 0;
    uint8_t *bb = malloc(40100);
    n = netip_pkt(bb, 1531, big, 0);
    CHECK(disc_netip_parse(bb, n, &d) < 0, "oversized body");
    free(big);
    free(bb);

    /* The broadcast set and its reply. */
    n = netip_pkt(buf, 1531, NETCOMMON, 0);
    disc_netip_parse(buf, n, &d);
    n = disc_netip_set(buf, sizeof buf, &d, "192.168.1.77", "255.255.255.0", "192.168.1.1", "admin", "pw");
    char hash[9];
    md5_sofia("pw", hash);
    CHECK(n > 20 && (buf[14] | buf[15] << 8) == 1532 && strstr((char *)buf + 20, "\"HostIP\":\"0x4D01A8C0\"") &&
          strstr((char *)buf + 20, "\"DvrMac\":\"00:12:31:4f:2a:10\"") && strstr((char *)buf + 20, hash),
          "set: %.*s", (int)(n > 20 ? n - 20 : 0), buf + 20);
    CHECK(disc_netip_set(buf, 30, &d, "192.168.1.77", "255.255.255.0", "192.168.1.1", "admin", "pw") == 0,
          "set does not fit");
    disc_device_t nomac = d;
    nomac.mac[0] = 0;
    CHECK(disc_netip_set(buf, sizeof buf, &nomac, "192.168.1.77", "255.255.255.0", "", "admin", "") == 0,
          "set needs a MAC");
    n = netip_pkt(buf, 1533, "{\"Ret\":100}", 0);
    CHECK(disc_netip_set_reply(buf, n) == 100, "set reply");
    n = netip_pkt(buf, 1533, "{\"Ret\":203}", 0);
    CHECK(disc_netip_set_reply(buf, n) == 203, "set reply 203");
    CHECK(disc_netip_set_reply(buf, 19) < 0, "short set reply");
}

/* ---- ONVIF ---------------------------------------------------------------- */

static void test_onvif(void)
{
    size_t len;
    char *x = load("onvif_openipc.xml", &len);
    disc_device_t d;
    CHECK(disc_onvif_parse(x, len, &d) == 0, "OpenIPC ProbeMatches");
    CHECK(!strcmp(d.ip, "192.168.1.175") && d.http_port == 80 && !strcmp(d.xaddr, "http://192.168.1.175:80/onvif/device_service"),
          "ip %s port %d xaddr %s", d.ip, d.http_port, d.xaddr);
    CHECK(!strcmp(d.mac, "b4:c9:b9:00:00:01") && !strcmp(d.vendor, "OpenIPC") && !strcmp(d.model, "SigmaStar") &&
          !strcmp(d.name, "ssc325de-sc2239"), "mac %s vendor %s model %s name %s", d.mac, d.vendor, d.model, d.name);
    CHECK(!strcmp(d.uuid, "urn:uuid:00000000-0000-5000-a000-b4c9b9000001"), "uuid %s", d.uuid);
    hammer(onvif_bytes, (const uint8_t *)x, len, "onvif openipc");
    free(x);

    x = load("onvif_xm.xml", &len);
    CHECK(disc_onvif_parse(x, len, &d) == 0, "Xiongmai ProbeMatches");
    CHECK(!strcmp(d.ip, "192.168.1.53") && d.http_port == 8899 && !d.mac[0] && !strcmp(d.model, "IPC-model") &&
          !strcmp(d.name, "NVT"), "ip %s port %d model %s name %s", d.ip, d.http_port, d.model, d.name);
    hammer(onvif_bytes, (const uint8_t *)x, len, "onvif xm");
    free(x);

    /* Our own Probe, heard back on the multicast group, is no match. */
    char probe[1024];
    size_t pl = disc_onvif_probe(probe, sizeof probe, "uuid:1");
    CHECK(pl > 0 && strstr(probe, "NetworkVideoTransmitter"), "probe");
    CHECK(disc_onvif_parse(probe, pl, &d) < 0, "own probe");
    CHECK(disc_onvif_probe(probe, 100, "uuid:1") == 0, "probe does not fit");

    static const char odd[] =
        "<e:Envelope><e:Body><x:ProbeMatches><x:ProbeMatch>"
        "<a:EndpointReference><a:Address>urn:uuid:1&amp;2</a:Address></a:EndpointReference>"
        "<x:Scopes>\n onvif://www.onvif.org/name/Front%20door onvif://www.onvif.org/Hardware/HW%01 \n"
        "onvif://www.onvif.org/MAC/aa-bb-cc-dd-ee-ff</x:Scopes>"
        "<x:XAddrs>http://[fe80::1]/onvif/device_service https://10.0.0.9/x http://cam.local/x "
        "http://10.0.0.8:8080/onvif/device_service</x:XAddrs>"
        "</x:ProbeMatch></x:ProbeMatches></e:Body></e:Envelope>";
    CHECK(disc_onvif_parse(odd, sizeof odd - 1, &d) == 0 && !strcmp(d.ip, "10.0.0.8") && d.http_port == 8080 &&
          !strcmp(d.name, "Front door") && !strcmp(d.model, "HW?") && !strcmp(d.mac, "aa:bb:cc:dd:ee:ff") &&
          !strcmp(d.uuid, "urn:uuid:1&2"), "odd ProbeMatch: %s:%d '%s' '%s' %s %s", d.ip, d.http_port, d.name,
          d.model, d.mac, d.uuid);
    static const char *bad[] = {
        "<ProbeMatch><XAddrs>http://cam.local/</XAddrs></ProbeMatch>",
        "<ProbeMatch><XAddrs></XAddrs></ProbeMatch>",
        "<ProbeMatch><XAddrs>http://10.0.0.1/</XAddrs>",
        "<ProbeMatches/>",
        "<ProbeMatch/>",
        "<ProbeMatch><XAddrs>http://10.0.0.1:99999/</XAddrs></ProbeMatch>",
        "<ProbeMatch><XAddrs>http://10.0.0.1:0/</XAddrs></ProbeMatch>",
        "<", "", "<ProbeMatch",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i)
        CHECK(disc_onvif_parse(bad[i], strlen(bad[i]), &d) < 0, "bad ProbeMatch %zu", i);

    char out[64];
    size_t from = 0;
    static const char prof[] = "<r><trt:Profiles fixed=\"true\" token=\"main&amp;1\"><tt:Name>a</tt:Name></trt:Profiles>"
                               "<trt:Profiles token='sub'/><Profiles token=\"x\"></r>";
    CHECK(disc_xml_attr(prof, sizeof prof - 1, "Profiles", "token", out, sizeof out, &from) == 0 && !strcmp(out, "main&1"),
          "attr 1 %s", out);
    CHECK(disc_xml_attr(prof, sizeof prof - 1, "Profiles", "token", out, sizeof out, &from) == 0 && !strcmp(out, "sub"),
          "attr 2 %s", out);
    CHECK(disc_xml_attr(prof, sizeof prof - 1, "Profiles", "token", out, sizeof out, &from) < 0, "unclosed element");
    CHECK(disc_xml_text("<a>0123456789</a>", 17, "a", out, 5, NULL) < 0, "text does not fit");
}

/* ---- DHIP ------------------------------------------------------------------- */

static const char DEVINFO[] =
    "{\"mac\":\"3c:ef:8c:00:00:01\",\"method\":\"client.notifyDevInfo\",\"params\":{\"deviceInfo\":{"
    "\"AlarmInputChannels\":0,\"DeviceClass\":\"IPC\",\"DeviceType\":\"IPC-HFW1230S\",\"HttpPort\":80,"
    "\"IPv4Address\":{\"DefaultGateway\":\"192.168.1.1\",\"DhcpEnable\":false,\"IPAddress\":\"192.168.1.108\","
    "\"SubnetMask\":\"255.255.255.0\"},\"IPv6Address\":{\"IPAddress\":\"fe80::1/64\"},\"MachineName\":\"Gate\","
    "\"Manufacturer\":\"Dahua\",\"Port\":37777,\"SerialNo\":\"5J0000000000001\",\"Vendor\":\"Dahua\","
    "\"Version\":\"2.800.0000000.25.R\",\"VideoInputChannels\":1}}}";

static size_t dhip_pkt(uint8_t *buf, const char *json, uint32_t lie_msg, uint32_t magic)
{
    size_t jl = strlen(json);
    uint32_t h[8] = { 32, magic, 0, 0, (uint32_t)jl, 0, lie_msg ? lie_msg : (uint32_t)jl, 0 };
    for (int i = 0; i < 8; ++i)
        for (int k = 0; k < 4; ++k) buf[4 * i + k] = (uint8_t)(h[i] >> (8 * k));
    memcpy(buf + 32, json, jl);
    return 32 + jl;
}

static void test_dhip(void)
{
    uint8_t buf[4096];
    size_t n = disc_dhip_search(buf, sizeof buf);
    disc_device_t d;
    CHECK(n > 32 && !memcmp(buf + 4, "DHIP", 4) && buf[0] == 0x20 && strstr((char *)buf + 32, "DHDiscover.search"),
          "search");
    CHECK(disc_dhip_parse(buf, n, &d) < 0, "our own search heard back");
    CHECK(disc_dhip_search(buf, 40) == 0, "search does not fit");

    n = dhip_pkt(buf, DEVINFO, 0, 0x50494844);
    CHECK(disc_dhip_parse(buf, n, &d) == 0, "notifyDevInfo parses");
    CHECK(!strcmp(d.ip, "192.168.1.108") && !strcmp(d.mask, "255.255.255.0") && !strcmp(d.gateway, "192.168.1.1") &&
          d.dhcp == 0, "addresses %s %s %s %d", d.ip, d.mask, d.gateway, d.dhcp);
    CHECK(!strcmp(d.mac, "3c:ef:8c:00:00:01") && d.http_port == 80 && d.dh_port == 37777 &&
          !strcmp(d.model, "IPC-HFW1230S") && !strcmp(d.name, "Gate") && !strcmp(d.vendor, "Dahua") &&
          !strcmp(d.serial, "5J0000000000001") && d.channels == 1, "fields %s %s %s", d.mac, d.model, d.vendor);
    hammer(disc_dhip_parse, buf, n, "dhip");

    /* White-label firmware: "Private" says nothing; Dahua's search means
     * Dahua's make, unless Manufacturer names a real one. */
    {
        static const struct { const char *vendor, *maker, *want; } V[] = {
            { "Private", "Dahua", "Dahua" }, { "Private", "General", "Dahua" },
            { "General", "", "Dahua" }, { "", "Acme", "Acme" }, { "Private", "Acme", "Acme" },
            { "Lorex", "Dahua", "Lorex" },
        };
        for (size_t i = 0; i < sizeof V / sizeof V[0]; ++i) {
            char js[2048];
            const char *a = strstr(DEVINFO, "\"Manufacturer\""), *b = strstr(DEVINFO, ",\"Version\"");
            snprintf(js, sizeof js, "%.*s\"Manufacturer\":\"%s\",\"Port\":37777,\"SerialNo\":\"5J0000000000001\","
                     "\"Vendor\":\"%s\"%s", (int)(a - DEVINFO), DEVINFO, V[i].maker, V[i].vendor, b);
            n = dhip_pkt(buf, js, 0, 0x50494844);
            CHECK(disc_dhip_parse(buf, n, &d) == 0 && !strcmp(d.vendor, V[i].want), "vendor %s/%s -> %s (%s)",
                  V[i].vendor, V[i].maker, V[i].want, d.vendor);
        }
    }

    /* A name in another script stays UTF-8; a byte that is not UTF-8
     * (GB2312 from an old firmware) is '?', and a control byte goes. */
    {
        static const struct { const char *sent, *want; } N[] = {
            /* JSON escapes, as a device may send them (the C source has
             * the backslash itself) */
            { "\\u041a\\u0430\\u043c\\u0435\\u0440\\u0430 \\u4e2d\\u95e8", "Камера 中门" },
            { "Caf\\u00e9\\u0007", "Café" },
            /* raw bytes: an overlong '/' and a surrogate are no UTF-8 */
            { "A\xc0\xaf" "B\xed\xa0\x80" "C", "A??B???C" },
        };
        for (size_t i = 0; i < sizeof N / sizeof N[0]; ++i) {
            char js[2048];
            const char *a = strstr(DEVINFO, "\"MachineName\":\"Gate\""), *b = a + strlen("\"MachineName\":\"Gate\"");
            snprintf(js, sizeof js, "%.*s\"MachineName\":\"%s\"%s", (int)(a - DEVINFO), DEVINFO, N[i].sent, b);
            n = dhip_pkt(buf, js, 0, 0x50494844);
            CHECK(disc_dhip_parse(buf, n, &d) == 0 && !strcmp(d.name, N[i].want), "name %s (%s)", N[i].want, d.name);
        }
    }

    n = dhip_pkt(buf, DEVINFO, 0xffffffffu, 0x50494844);
    CHECK(disc_dhip_parse(buf, n, &d) == 0, "message length beyond the datagram");
    n = dhip_pkt(buf, DEVINFO, 0, 0x50494845);
    CHECK(disc_dhip_parse(buf, n, &d) < 0, "bad magic");
    static const char *bad[] = {
        "{\"method\":\"client.notifyDevInfo\",\"params\":{\"deviceInfo\":{\"IPv4Address\":{\"IPAddress\":\"1.2.3\"}}}}",
        "{\"method\":\"client.notifyDevInfo\",\"params\":{\"deviceInfo\":{}}}",
        "{\"method\":\"client.notifyDevInfo\",\"params\":[]}",
        "{\"method\":7,\"params\":{\"deviceInfo\":{\"IPv4Address\":{\"IPAddress\":\"1.2.3.4\"}}}}",
        "{\"method\":\"other\",\"params\":{\"deviceInfo\":{\"IPv4Address\":{\"IPAddress\":\"1.2.3.4\"}}}}",
        "", "{", "[]",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        n = dhip_pkt(buf, bad[i], 0, 0x50494844);
        CHECK(disc_dhip_parse(buf, n, &d) < 0, "bad devinfo %zu", i);
    }
    n = dhip_pkt(buf, "{\"method\":\"client.notifyDevInfo\",\"params\":{\"deviceInfo\":{\"IPv4Address\":"
                      "{\"IPAddress\":\"1.2.3.4\",\"SubnetMask\":\"nope\",\"DhcpEnable\":\"yes\"},\"HttpPort\":-1,"
                      "\"Port\":70000,\"MAC\":\"00-11-22-33-44-55\",\"DeviceClass\":\"NVR\"}}}", 0, 0x50494844);
    CHECK(disc_dhip_parse(buf, n, &d) == 0 && !d.mask[0] && d.dhcp == -1 && d.http_port == 80 &&
          d.dh_port == 37777 && !strcmp(d.mac, "00:11:22:33:44:55") && !strcmp(d.model, "NVR"),
          "odd devinfo: mask '%s' dhcp %d http %d mac %s", d.mask, d.dhcp, d.http_port, d.mac);
    CHECK(disc_dhip_parse(buf, 31, &d) < 0, "short header");
}

/* ---- devices, URLs, plans ----------------------------------------------------------- */

static int used_odd(const char *ip, void *u)
{
    (void)u;
    int last = atoi(strrchr(ip, '.') + 1);
    return last % 2 == 1 || last == 20;
}

static int find_ip(const disc_device_t *t, int n, const char *ip);

static void test_devices(void)
{
    char m[32];
    CHECK(disc_mac_norm("AA-BB-CC-DD-EE-FF", m, sizeof m) == 0 && !strcmp(m, "aa:bb:cc:dd:ee:ff"), "mac -");
    CHECK(disc_mac_norm("aabb.ccdd.eeff", m, sizeof m) == 0 && !strcmp(m, "aa:bb:cc:dd:ee:ff"), "mac .");
    CHECK(disc_mac_norm("AABBCCDDEEFF", m, sizeof m) == 0, "mac bare");
    CHECK(disc_mac_norm("00:00:00:00:00:00", m, sizeof m) < 0 && !m[0], "zero mac");
    CHECK(disc_mac_norm("aa:bb:cc:dd:ee", m, sizeof m) < 0 && disc_mac_norm("aa:bb:cc:dd:ee:ff:00", m, sizeof m) < 0 &&
          disc_mac_norm("gg:bb:cc:dd:ee:ff", m, sizeof m) < 0, "bad macs");

    disc_device_t a = { .ip = "10.0.0.5", .mac = "aa:bb:cc:dd:ee:ff", .protos = DISC_NETIP, .netip_port = 34567,
                        .vendor = "Xiongmai", .seen = 5, .dhcp = -1 };
    disc_device_t b = { .ip = "10.0.0.5", .protos = DISC_ONVIF, .http_port = 8899, .vendor = "Acme",
                        .xaddr = "http://10.0.0.5:8899/onvif/device_service", .seen = 9, .dhcp = -1 };
    disc_device_t c = { .ip = "10.0.0.6", .mac = "aa:bb:cc:dd:ee:00", .seen = 1, .dhcp = -1 };
    CHECK(disc_same(&a, &b) && !disc_same(&a, &c) && !disc_same(&b, &c), "same");
    disc_merge(&a, &b);
    CHECK(a.protos == (DISC_NETIP | DISC_ONVIF) && a.http_port == 8899 && a.seen == 9 && !strcmp(a.vendor, "Acme") &&
          a.xaddr[0], "merge: protos %u vendor %s", a.protos, a.vendor);
    /* Named by the most preferred protocol that answered (NETIP, DHIP,
     * ONVIF, SADP), whichever answered first: an XM camera with a SADP
     * responder is not a Hikvision device. */
    disc_device_t x = { .ip = "10.0.0.7", .protos = DISC_SADP, .vendor = "Hikvision", .model = "DS-2CD", .dhcp = -1 };
    disc_device_t xn = { .ip = "10.0.0.7", .protos = DISC_NETIP, .vendor = "Xiongmai", .model = "IPC",
                         .name = "LocalHost", .dhcp = -1 };
    disc_device_t xo = { .ip = "10.0.0.7", .protos = DISC_ONVIF, .vendor = "Acme", .model = "Cam", .dhcp = -1 };
    disc_merge(&x, &xn);
    CHECK(!strcmp(x.vendor, "Xiongmai") && !strcmp(x.model, "IPC") && !strcmp(x.name, "LocalHost") &&
              x.id_proto == DISC_NETIP && x.protos == (DISC_SADP | DISC_NETIP),
          "SADP, then NETIP: the NETIP camera (%s %s)", x.vendor, x.model);
    disc_merge(&x, &(disc_device_t){ .ip = "10.0.0.7", .protos = DISC_SADP, .vendor = "Hikvision",
                                     .model = "DS-2CD", .dhcp = -1 });
    CHECK(!strcmp(x.vendor, "Xiongmai") && !strcmp(x.model, "IPC"), "SADP again: still the NETIP camera");
    disc_merge(&xo, &(disc_device_t){ .ip = "10.0.0.7", .protos = DISC_SADP, .vendor = "Hikvision",
                                      .model = "DS-2CD", .dhcp = -1 });
    CHECK(!strcmp(xo.vendor, "Acme") && !strcmp(xo.model, "Cam") && xo.id_proto == DISC_ONVIF,
          "ONVIF, then SADP: the ONVIF camera (%s)", xo.vendor);
    /* An XM camera's own NETIP answer may name no model (no Version, no DeviceType)
     * and its SADP responder says Hikvision, a DS-... model and a name:
     * whichever answers first, the row is the XM camera's, with no model
     * and no host name of SADP's (a field failure: "Xiongmai / DS-2CD...").
     * The same for a Dahua camera answering SADP. */
    for (int order = 0; order < 2; ++order) {
        disc_device_t sa = { .ip = "10.0.0.11", .mac = "00:12:31:aa:bb:cc", .protos = DISC_SADP,
                             .vendor = "Hikvision", .model = "DS-2CD2032-I", .name = "HIKCAM", .sdk_port = 8000,
                             .dhcp = -1 };
        disc_device_t xm = { .ip = "10.0.0.11", .mac = "00:12:31:aa:bb:cc", .protos = DISC_NETIP,
                             .vendor = "Xiongmai", .name = "XM-Yard", .netip_port = 34567, .dhcp = -1 };
        disc_device_t t[2];
        int n = 0;
        disc_table_add(t, &n, 2, order ? &sa : &xm);
        disc_table_add(t, &n, 2, order ? &xm : &sa);
        disc_table_add(t, &n, 2, &sa);              /* SADP heard again */
        CHECK(n == 1 && !strcmp(t[0].vendor, "Xiongmai") && !t[0].model[0] && !strcmp(t[0].name, "XM-Yard") &&
                  t[0].id_proto == DISC_NETIP && t[0].protos == (DISC_NETIP | DISC_SADP) && t[0].sdk_port == 8000,
              "XM camera with SADP, %s first: '%s' '%s' '%s' id %u", order ? "SADP" : "NETIP", t[0].vendor,
              t[0].model, t[0].name, t[0].id_proto);
        disc_device_t dh = { .ip = "10.0.0.12", .protos = DISC_DHIP, .vendor = "Dahua", .model = "IPC-HFW1230S",
                             .dhcp = -1 };
        disc_device_t sb = sa;
        snprintf(sb.ip, sizeof sb.ip, "10.0.0.12");
        sb.mac[0] = 0;
        disc_device_t m = order ? sb : dh;
        disc_merge(&m, order ? &dh : &sb);
        CHECK(!strcmp(m.vendor, "Dahua") && !strcmp(m.model, "IPC-HFW1230S") && !m.name[0] && m.id_proto == DISC_DHIP,
              "Dahua camera with SADP, %s first: '%s' '%s' '%s'", order ? "SADP" : "DHIP", m.vendor, m.model, m.name);
    }
    /* A Hikvision camera whose ONVIF scopes name no manufacturer: SADP's
     * "Hikvision" fills that gap, either order (only NETIP and DHIP keep
     * SADP out). */
    for (int order = 0; order < 2; ++order) {
        disc_device_t ov = { .ip = "10.0.0.14", .protos = DISC_ONVIF, .model = "DS-2CD2143G2-I", .name = "Hall",
                             .dhcp = -1 };
        disc_device_t sa = { .ip = "10.0.0.14", .protos = DISC_SADP, .vendor = "Hikvision", .model = "DS-2CD2143G2-I",
                             .dhcp = -1 };
        disc_device_t t[2];
        int n = 0;
        disc_table_add(t, &n, 2, order ? &sa : &ov);
        disc_table_add(t, &n, 2, order ? &ov : &sa);
        CHECK(n == 1 && !strcmp(t[0].vendor, "Hikvision") && !strcmp(t[0].model, "DS-2CD2143G2-I") &&
                  !strcmp(t[0].name, "Hall") && t[0].id_proto == DISC_ONVIF,
              "ONVIF without a manufacturer and SADP, %s first: '%s' '%s' '%s'", order ? "SADP" : "ONVIF",
              t[0].vendor, t[0].model, t[0].name);
    }
    /* NETIP and DHIP of a camera, either order: DHIP's vendor (NETIP's
     * "Xiongmai" is no vendor), NETIP's model. */
    for (int order = 0; order < 2; ++order) {
        disc_device_t n = { .ip = "10.0.0.9", .protos = DISC_NETIP, .vendor = "Xiongmai", .model = "IPC", .dhcp = -1 };
        disc_device_t dh = { .ip = "10.0.0.9", .protos = DISC_DHIP, .vendor = "Acme", .model = "DH-1", .dhcp = -1 };
        disc_device_t m = order ? dh : n;
        disc_merge(&m, order ? &n : &dh);
        CHECK(!strcmp(m.vendor, "Acme") && !strcmp(m.model, "IPC"), "NETIP and DHIP, %s first: %s %s",
              order ? "DHIP" : "NETIP", m.vendor, m.model);
    }
    disc_device_t moved = { .ip = "10.0.0.50", .mac = "aa:bb:cc:dd:ee:ff", .protos = DISC_NETIP, .seen = 12, .dhcp = -1 };
    disc_merge(&a, &moved);
    CHECK(!strcmp(a.ip, "10.0.0.50") && !a.xaddr[0], "moved: %s xaddr '%s'", a.ip, a.xaddr);

    cam_addr_t ca;
    CHECK(disc_addr(&a, DISC_NETIP, "admin", "pw", &ca) == 0 &&
          !strcmp(cam_s(&ca), "netip://admin:pw@10.0.0.50:34567/?ch=0&stream=main") && !ca.sub_path[0],
          "netip %s", cam_s(&ca));
    /* discovery.dahua_native, on by default: Dahua's own protocol, on the
     * port its search gave; off: its RTSP path. */
    CHECK(disc_dahua_native(), "dahua_native on by default");
    disc_set_dahua_native(0);
    CHECK(disc_addr(&a, DISC_DHIP, "", NULL, &ca) == 0 &&
          !strcmp(cam_s(&ca), "rtsp://admin@10.0.0.50:554/cam/realmonitor?channel=1&subtype=0") &&
          !strcmp(ca.sub_path, "/cam/realmonitor?channel=1&subtype=1"), "dhip, off: %s", cam_s(&ca));
    disc_set_dahua_native(1);
    CHECK(disc_addr(&a, DISC_DHIP, "", NULL, &ca) == 0 &&
          !strcmp(cam_s(&ca), "dahua://admin@10.0.0.50:37777/?ch=0&stream=main") && !ca.sub_path[0],
          "dhip, native %s", cam_s(&ca));
    a.dh_port = 3777;
    CHECK(disc_addr(&a, DISC_DHIP, "op", "pw", &ca) == 0 &&
          !strcmp(cam_s(&ca), "dahua://op:pw@10.0.0.50:3777/?ch=0&stream=main"), "dhip, native, its port %s",
          cam_s(&ca));
    disc_set_dahua_native(0);
    CHECK(disc_addr_with(&a, DISC_DHIP, 1, "op", "pw", &ca) == 0 && cam_is(&ca, "dahua") &&
          disc_addr(&a, DISC_DHIP, "op", "pw", &ca) == 0 && cam_is(&ca, "rtsp"), "native given, and back to RTSP");
    CHECK(disc_addr(&a, DISC_ONVIF, "admin", "pw", &ca) < 0, "onvif needs the device");
    /* Any characters in the login: it goes into fields, never a URL. */
    static const char odd[] = "p@ss:w/o?r#d \"x\" \\y %41 z";
    CHECK(disc_addr(&a, DISC_NETIP, "ad:m@in", odd, &ca) == 0 && !strcmp(ca.user, "ad:m@in") &&
          !strcmp(ca.password, odd) && !strcmp(ca.host, "10.0.0.50"), "any login: %s", ca.password);
    char longpw[200];
    memset(longpw, 'x', sizeof longpw - 1);
    longpw[sizeof longpw - 1] = 0;
    CHECK(disc_addr(&a, DISC_NETIP, "admin", longpw, &ca) < 0, "a password too long");
    CHECK(disc_cred_ok("p:w!$%", 0) && disc_cred_ok("a b", 0) && disc_cred_ok("x/y", 0) && disc_cred_ok("\x01", 0) &&
              disc_cred_ok(odd, 0) && disc_cred_ok("ad:min", 1) && !disc_cred_ok(longpw, 0),
          "cred_ok: anything that fits");

    uint32_t v;
    CHECK(disc_ip_parse("10.0.0.1", &v) == 0 && v == 0x0a000001, "ip parse");
    CHECK(disc_ip_parse("10.0.0.256", &v) < 0 && disc_ip_parse("10.0.0", &v) < 0 && disc_ip_parse(" 1.2.3.4", &v) < 0 &&
          disc_ip_parse("1.2.3.4 ", &v) < 0 && disc_ip_parse("+1.2.3.4", &v) < 0 && disc_ip_parse("", &v) < 0, "bad ips");
    CHECK(disc_mask_prefix("255.255.255.0") == 24 && disc_mask_prefix("255.255.254.0") == 23 &&
          disc_mask_prefix("255.0.255.0") < 0 && disc_mask_prefix("0.0.0.0") == 0, "prefix");

    char plan[8][16];
    int k = disc_plan("192.168.1.18", "255.255.255.0", 4, used_odd, NULL, plan);
    CHECK(k == 4 && !strcmp(plan[0], "192.168.1.18") && !strcmp(plan[1], "192.168.1.22") &&
          !strcmp(plan[2], "192.168.1.24") && !strcmp(plan[3], "192.168.1.26"), "plan %d %s %s", k, plan[0], plan[1]);
    k = disc_plan("192.168.1.252", "255.255.255.0", 4, NULL, NULL, plan);
    CHECK(k == 3 && !strcmp(plan[2], "192.168.1.254"), "plan stops at the broadcast address: %d", k);
    CHECK(disc_plan("192.168.1.0", "255.255.255.0", 1, NULL, NULL, plan) == 0, "network address is no start");
    CHECK(disc_plan("192.168.1.5", "255.0.255.0", 1, NULL, NULL, plan) == 0, "bad mask");

    cam_addr_t na = cam_url("netip://u:p@h/");
    snprintf(na.password, sizeof na.password, "%s", odd);
    char *t = disc_cameras_with("[{\"protocol\":\"rtsp\",\"host\":\"a\",\"name\":\"A\"}]", 3, &na, "C", 1, NULL);
    cJSON *arr = t ? cJSON_Parse(t) : NULL, *c2 = cJSON_GetArrayItem(arr, 2);
    CHECK(cJSON_GetArraySize(arr) == 3 &&
          !strcmp(cJSON_GetObjectItem(cJSON_GetArrayItem(arr, 0), "host")->valuestring, "a") &&
          !strcmp(cJSON_GetObjectItem(cJSON_GetArrayItem(arr, 1), "protocol")->valuestring, "") &&
          !strcmp(cJSON_GetObjectItem(c2, "name")->valuestring, "C") &&
          !strcmp(cJSON_GetObjectItem(c2, "protocol")->valuestring, "netip") &&
          !strcmp(cJSON_GetObjectItem(c2, "password")->valuestring, odd) &&
          !strcmp(cJSON_GetObjectItem(c2, "user")->valuestring, "u") && !cJSON_GetObjectItem(c2, "url"),
          "cameras_with %s", t);
    cJSON *ss = cJSON_GetObjectItem(c2, "snapshot_source");
    CHECK(cJSON_IsString(ss) && !strcmp(ss->valuestring, "nvr"),
          "a NETIP camera added: the recorder's own snapshots (XM's are the sub-stream's size)");
    ss = cJSON_GetObjectItem(c2, "time_sync");
    CHECK(cJSON_IsString(ss) && !strcmp(ss->valuestring, "on"), "a camera added: its clock set to the recorder's");
    cJSON_Delete(arr);
    free(t);
    {
        cam_addr_t ra = cam_url("rtsp://h/live");
        t = disc_cameras_with("[]", 1, &ra, "R", 1, NULL);
        arr = t ? cJSON_Parse(t) : NULL;
        CHECK(arr && !cJSON_GetObjectItem(cJSON_GetArrayItem(arr, 0), "snapshot_source"),
              "an RTSP camera added: its snapshot source left to the default (%s)", t ? t : "");
        cJSON_Delete(arr);
        free(t);
        t = disc_cameras_with("[]", 1, &ra, "R", 1, NULL);
        CHECK(t && !strstr(t, "time_sync"), "... no clock to set over RTSP alone: %s", t);
        free(t);
        ra.onvif_port = 80;
        t = disc_cameras_with("[]", 1, &ra, "R", 1, NULL);
        CHECK(t && strstr(t, "time_sync"), "... over its ONVIF: %s", t);
        free(t);
        t = disc_cameras_with("[]", 1, &ra, "R", 0, NULL);
        CHECK(t && !strstr(t, "time_sync"), "... its clock left alone when told so: %s", t);
        free(t);
        disc_extra_t x = { "onvif", "camera", 8000 };
        t = disc_cameras_with("[]", 1, &na, "R", 1, &x);
        CHECK(t && strstr(t, "\"events\":\"onvif\"") && strstr(t, "\"snapshot_source\":\"camera\"") &&
              strstr(t, "\"snapshot_port\":8000"), "a camera added with its settings: %s", t);
        free(t);
        cam_addr_t da = cam_url("dahua://h/");
        snprintf(da.transport, sizeof da.transport, "dvrip");
        t = disc_cameras_with("[]", 1, &da, "R", 1, NULL);
        CHECK(t && strstr(t, "\"transport\":\"dvrip\""), "Dahua's transport as chosen: %s", t);
        free(t);
        ra = cam_url("rtmp://h/live/cam1");
        t = disc_cameras_with("[]", 1, &ra, "R", 1, NULL);
        CHECK(t && !strstr(t, "time_sync"), "an RTMP server's stream has no clock to set: %s", t);
        free(t);
    }
    na = cam_url("netip://h/");
    na.onvif_port = 8899;
    snprintf(na.onvif_path, sizeof na.onvif_path, "/onvif/device_service");
    t = disc_cameras_with("[{\"protocol\":\"rtsp\",\"host\":\"a\"},{\"protocol\":\"rtsp\",\"host\":\"b\"}]", 1,
                          &na, "N", 0, NULL);
    CHECK(t && strstr(t, "\"host\":\"h\"") && !strstr(t, "\"host\":\"a\"") && strstr(t, "\"host\":\"b\"") &&
              strstr(t, "\"onvif_port\":8899") && strstr(t, "\"onvif_path\":\"/onvif/device_service\""),
          "replace, with the ONVIF device service %s", t);
    free(t);
    /* An empty slot's Record Mode, set before the camera, stays; a
     * camera replaced takes nothing of the one before. */
    t = disc_cameras_with("[{\"protocol\":\"rtsp\",\"host\":\"a\",\"record_sub\":\"on\"},"
                          "{\"protocol\":\"\",\"record_sub\":\"auto\",\"record_main\":\"manual\","
                          "\"snapshots\":\"off\"}]", 2, &na, "N", 1, NULL);
    arr = t ? cJSON_Parse(t) : NULL;
    cJSON *slot2 = cJSON_GetArrayItem(arr, 1), *s2 = cJSON_GetObjectItem(slot2, "record_sub"),
          *m2 = cJSON_GetObjectItem(slot2, "record_main"), *n2 = cJSON_GetObjectItem(slot2, "snapshots");
    CHECK(cJSON_IsString(s2) && !strcmp(s2->valuestring, "auto") && cJSON_IsString(m2) &&
              !strcmp(m2->valuestring, "manual") && cJSON_IsString(n2) && !strcmp(n2->valuestring, "off"),
          "an empty slot's Record Mode kept: %s", t);
    cJSON_Delete(arr);
    free(t);
    t = disc_cameras_with("[{\"protocol\":\"rtsp\",\"host\":\"a\",\"record_sub\":\"on\"}]", 1, &na, "N", 1, NULL);
    CHECK(t && !strstr(t, "record_sub"), "a camera replaced: its record_sub not taken over: %s", t);
    free(t);
    CHECK(!disc_cameras_with("{}", 1, &na, "", 1, NULL) && !disc_cameras_with("[]", 0, &na, "", 1, NULL) &&
          !disc_cameras_with("[]", 999, &na, "", 1, NULL), "cameras_with refuses");

    CHECK(disc_proto_bits("all") == DISC_ALL && disc_proto_bits("netip, dhip") == (DISC_NETIP | DISC_DHIP) &&
          disc_proto_bits("netip,ftp") == 0, "proto bits");
    CHECK(disc_set_prefer("dhip") == 0 && disc_set_prefer("onvif,netip,dhip") == 0 && disc_set_prefer("x") < 0,
          "prefer");
    CHECK(disc_set_prefer("netip,sadp,onvif,dhip") == 0 && disc_set_prefer("hikvision,dhip") == 0,
          "prefer with sadp");
    /* A list that puts SADP first adds a camera over it, but a NETIP
     * camera is still named by NETIP: its SADP answer is a responder's. */
    disc_set_prefer("sadp,onvif");
    disc_device_t h = { .ip = "10.0.0.8", .protos = DISC_NETIP, .vendor = "Xiongmai", .dhcp = -1 };
    disc_merge(&h, &(disc_device_t){ .ip = "10.0.0.8", .protos = DISC_SADP, .vendor = "Hikvision",
                                     .model = "DS-2CD", .dhcp = -1 });
    CHECK(!strcmp(h.vendor, "Xiongmai") && !h.model[0] && h.id_proto == DISC_NETIP, "sadp first: %s %s", h.vendor,
          h.model);
    /* SADP named first (no DeviceName), ONVIF fills the name in, NETIP
     * (no HostName) takes over: SADP's vendor and model go, the ONVIF
     * name stays, in either order of the last two. */
    for (int order = 0; order < 2; ++order) {
        disc_device_t t[2];
        int n = 0;
        disc_device_t sa = { .ip = "10.0.0.13", .protos = DISC_SADP, .vendor = "Hikvision", .model = "DS-2CD",
                             .dhcp = -1 };
        disc_device_t ov = { .ip = "10.0.0.13", .protos = DISC_ONVIF, .name = "Porch", .dhcp = -1 };
        disc_device_t xm = { .ip = "10.0.0.13", .protos = DISC_NETIP, .vendor = "Xiongmai", .dhcp = -1 };
        disc_table_add(t, &n, 2, &sa);
        disc_table_add(t, &n, 2, order ? &xm : &ov);
        disc_table_add(t, &n, 2, order ? &ov : &xm);
        disc_table_add(t, &n, 2, &sa);
        CHECK(n == 1 && !strcmp(t[0].vendor, "Xiongmai") && !t[0].model[0] && !strcmp(t[0].name, "Porch") &&
                  t[0].id_proto == DISC_NETIP,
              "SADP, %s: '%s' '%s' '%s'", order ? "NETIP, ONVIF" : "ONVIF, NETIP", t[0].vendor, t[0].model,
              t[0].name);
    }
    /* An address change: the camera's answers at its new address, SADP
     * and ONVIF without a MAC (one entry, named by SADP, its name
     * ONVIF's), fold into its NETIP row when NETIP tells the MAC there:
     * the row stays Xiongmai with no SADP model, the ONVIF name comes. */
    {
        disc_device_t t[3];
        int n = 0;
        disc_device_t xm = { .ip = "10.0.0.15", .mac = "00:12:31:aa:bb:dd", .protos = DISC_NETIP,
                             .vendor = "Xiongmai", .seen = 1, .dhcp = -1 };
        disc_table_add(t, &n, 3, &xm);
        disc_table_add(t, &n, 3, &(disc_device_t){ .ip = "10.0.0.16", .protos = DISC_SADP, .vendor = "Hikvision",
                                                     .model = "DS-2CD", .seen = 2, .dhcp = -1 });
        disc_table_add(t, &n, 3, &(disc_device_t){ .ip = "10.0.0.16", .protos = DISC_ONVIF, .name = "Porch",
                                                     .seen = 3, .dhcp = -1 });
        snprintf(xm.ip, sizeof xm.ip, "10.0.0.16");
        xm.seen = 4;
        disc_table_add(t, &n, 3, &xm);
        int k = find_ip(t, n, "10.0.0.16");
        CHECK(n == 1 && k == 0 && !strcmp(t[0].vendor, "Xiongmai") && !t[0].model[0] && !strcmp(t[0].name, "Porch") &&
                  t[0].protos == (DISC_NETIP | DISC_SADP | DISC_ONVIF),
              "moved: %d rows, '%s' '%s' '%s'", n, n ? t[0].vendor : "", n ? t[0].model : "", n ? t[0].name : "");
    }
    /* Between ONVIF and SADP, the list still decides; ONVIF's name fills
     * a SADP answer's gap. */
    disc_device_t ho = { .ip = "10.0.0.9", .protos = DISC_ONVIF, .vendor = "Acme", .name = "Hall", .dhcp = -1 };
    disc_merge(&ho, &(disc_device_t){ .ip = "10.0.0.9", .protos = DISC_SADP, .vendor = "Hikvision", .dhcp = -1 });
    CHECK(!strcmp(ho.vendor, "Hikvision") && !strcmp(ho.name, "Hall") && ho.id_proto == DISC_SADP,
          "sadp before onvif: %s %s", ho.vendor, ho.name);
    disc_set_prefer("netip,dhip,onvif,sadp");
}

/* ---- the table, filled as answers come ------------------------------------------------- */

static int find_ip(const disc_device_t *t, int n, const char *ip)
{
    for (int i = 0; i < n; ++i)
        if (!strcmp(t[i].ip, ip)) return i;
    return -1;
}

/* Answers one by one, as a scan hears them: each new device at the end,
 * the same device over another protocol merged into its entry (which stays
 * where it is), an answer saying nothing new not counted as a change. */
static void test_table(void)
{
    disc_device_t t[4];
    int n = 0;
    disc_device_t xm = { .ip = "10.0.0.5", .mac = "aa:bb:cc:dd:ee:01", .protos = DISC_NETIP, .netip_port = 34567,
                         .vendor = "Xiongmai", .seen = 1, .dhcp = -1, .scan = 3 };
    disc_device_t dh = { .ip = "10.0.0.7", .mac = "aa:bb:cc:dd:ee:02", .protos = DISC_DHIP, .vendor = "Dahua",
                         .seen = 1, .dhcp = -1, .scan = 3 };
    disc_device_t ov = { .ip = "10.0.0.5", .protos = DISC_ONVIF, .http_port = 8899, .vendor = "Acme",
                         .xaddr = "http://10.0.0.5:8899/onvif/device_service", .seen = 2, .dhcp = -1, .scan = 3 };
    CHECK(disc_table_add(t, &n, 4, &xm) == 1 && n == 1, "first answer: a device");
    CHECK(disc_table_add(t, &n, 4, &dh) == 1 && n == 2 && !strcmp(t[1].ip, "10.0.0.7"), "second: at the end");
    CHECK(disc_table_add(t, &n, 4, &ov) == 1 && n == 2 && t[0].protos == (DISC_NETIP | DISC_ONVIF) &&
          !strcmp(t[0].vendor, "Acme") && t[0].http_port == 8899 && !strcmp(t[0].mac, "aa:bb:cc:dd:ee:01"),
          "the same camera over ONVIF: one entry, in its place, protocols %u", t[0].protos);
    xm.seen = 9;
    CHECK(disc_table_add(t, &n, 4, &xm) == 0 && n == 2 && t[0].seen == 9, "heard again, nothing new: no change");
    xm.scan = 4;
    CHECK(disc_table_add(t, &n, 4, &xm) == 1 && t[0].scan == 4, "heard by the next scan: a change");
    disc_device_t ov0 = ov;
    ov0.scan = 0;                                   /* an address change's re-probe */
    CHECK(disc_table_add(t, &n, 4, &ov0) == 0 && t[0].scan == 4, "not a scan's answer: the scan it was heard by stays");

    /* ONVIF first (no MAC: keyed by address), then NETIP with the MAC. */
    n = 0;
    disc_device_t a = { .ip = "10.0.0.9", .protos = DISC_ONVIF, .seen = 1, .dhcp = -1 };
    disc_device_t b = { .ip = "10.0.0.8", .mac = "aa:bb:cc:dd:ee:08", .protos = DISC_NETIP, .seen = 1, .dhcp = -1 };
    disc_device_t c = { .ip = "10.0.0.9", .mac = "aa:bb:cc:dd:ee:09", .protos = DISC_NETIP, .seen = 2, .dhcp = -1 };
    disc_table_add(t, &n, 4, &a);
    disc_table_add(t, &n, 4, &b);
    CHECK(disc_table_add(t, &n, 4, &c) == 1 && n == 2 && find_ip(t, n, "10.0.0.9") == 0 &&
          !strcmp(t[0].mac, "aa:bb:cc:dd:ee:09") && t[0].protos == (DISC_NETIP | DISC_ONVIF),
          "the MAC learned later: still one entry, still first");

    /* A device moved to an address an old MAC-less entry still has: that
     * entry is folded in and taken out, the rest keeping their order. */
    n = 0;
    disc_device_t m1 = { .ip = "10.0.0.20", .mac = "aa:bb:cc:dd:ee:20", .protos = DISC_NETIP, .seen = 1, .dhcp = -1 };
    disc_device_t old = { .ip = "10.0.0.30", .protos = DISC_ONVIF, .seen = 1, .dhcp = -1 };
    disc_device_t m3 = { .ip = "10.0.0.40", .mac = "aa:bb:cc:dd:ee:40", .protos = DISC_DHIP, .seen = 1, .dhcp = -1 };
    disc_device_t moved = { .ip = "10.0.0.30", .mac = "aa:bb:cc:dd:ee:20", .protos = DISC_NETIP, .seen = 5, .dhcp = -1 };
    disc_table_add(t, &n, 4, &m1);
    disc_table_add(t, &n, 4, &old);
    disc_table_add(t, &n, 4, &m3);
    CHECK(disc_table_add(t, &n, 4, &moved) == 1 && n == 2 && !strcmp(t[0].ip, "10.0.0.30") &&
          t[0].protos == (DISC_NETIP | DISC_ONVIF) && !strcmp(t[1].ip, "10.0.0.40"), "moved: %d entries", n);

    /* Full: the one heard least recently goes, the order otherwise kept. */
    n = 0;
    for (int i = 0; i < 4; ++i) {
        disc_device_t d = { .protos = DISC_NETIP, .seen = 10 + i, .dhcp = -1 };
        snprintf(d.ip, sizeof d.ip, "10.0.1.%d", i);
        if (i == 2) d.seen = 1;
        disc_table_add(t, &n, 4, &d);
    }
    disc_device_t e = { .ip = "10.0.1.9", .protos = DISC_NETIP, .seen = 20, .dhcp = -1 };
    CHECK(disc_table_add(t, &n, 4, &e) == 1 && n == 4 && find_ip(t, n, "10.0.1.2") < 0 &&
          !strcmp(t[2].ip, "10.0.1.3") && !strcmp(t[3].ip, "10.0.1.9"), "full: the oldest out, the rest in order");
    int none = 0;
    CHECK(disc_table_add(t, &none, 0, &e) == 0 && none == 0, "no room at all: nothing");
}

/* ---- credentials ------------------------------------------------------------------------ */

static void test_creds(void)
{
    uint8_t d[20];
    sha1_raw("abc", 3, d);
    CHECK(d[0] == 0xa9 && d[1] == 0x99 && d[19] == 0x9d, "sha1 abc");
    char long_in[200];
    memset(long_in, 'a', sizeof long_in);
    sha1_raw(long_in, 56, d);                     /* the padding needs a second block */
    CHECK(d[0] == 0xc2 && d[19] == 0x99, "sha1 56: %02x..%02x", d[0], d[19]);
    char b[16];
    CHECK(base64_encode("ab", 2, b, sizeof b) == 0 && !strcmp(b, "YWI="), "b64 %s", b);
    CHECK(base64_encode("abc", 3, b, 4) < 0, "b64 does not fit");

    /* The digest example of ONVIF's Application Programmer's Guide. */
    static const unsigned char nonce[16] = { 0x2c, 0xaa, 0x88, 0xe8, 0x6f, 0xc0, 0x8a, 0x42,
                                             0x82, 0x42, 0xb3, 0x74, 0xce, 0xa6, 0x45, 0x96 };
    char sec[2048];
    CHECK(disc_wsse_header("user<1>", "userpassword", "2010-09-16T07:50:45Z", nonce, sec, sizeof sec) == 0 &&
          strstr(sec, ">tuOSpGlFlIXsozq4HFNeeGeFLEI=<") && strstr(sec, ">LKqI6G/AikKCQrN0zqZFlg==<") &&
          strstr(sec, "user&lt;1&gt;"), "wsse %s", sec);

    char h[33];
    disc_dahua_hash("admin", "secret", "Login to 2J0000", "1234567", h);
    CHECK(!strcmp(h, "17F04A414CF27D2A66B8297646D3FFE2"), "dahua hash %s", h);

}

/* ---- devices entered by hand ---------------------------------------------------------- */

static void test_manual(void)
{
    char err[96];
    cam_addr_t a, sub;
    disc_manual_t m = { .kind = DISC_MANUAL_NETIP, .host = "192.168.1.30", .pass = "pw", .dev_channel = 3 };
    CHECK(disc_manual_addr(&m, &a, err, sizeof err) == DISC_OK &&
          !strcmp(cam_s(&a), "netip://admin:pw@192.168.1.30:34567/?ch=2&stream=main") && !a.sub_path[0],
          "netip %s", cam_s(&a));
    m = (disc_manual_t){ .kind = DISC_MANUAL_DAHUA, .host = "nvr.local", .user = "op", .pass = "x" };
    CHECK(disc_manual_addr(&m, &a, err, sizeof err) == DISC_OK &&
          !strcmp(cam_s(&a), "rtsp://op:x@nvr.local:554/cam/realmonitor?channel=1&subtype=0") &&
          !strcmp(a.sub_path, "/cam/realmonitor?channel=1&subtype=1"), "dahua %s %s", cam_s(&a), a.sub_path);
    m = (disc_manual_t){ .kind = DISC_MANUAL_DAHUA_TCP, .host = "cam.local", .pass = "x", .dev_channel = 3 };
    CHECK(disc_manual_addr(&m, &a, err, sizeof err) == DISC_OK &&
          !strcmp(cam_s(&a), "dahua://admin:x@cam.local:37777/?ch=2&stream=main") && cam_addr_sub(&a, &sub) == 0,
          "dahua_tcp %s", cam_s(&a));
    m = (disc_manual_t){ .kind = DISC_MANUAL_RTSP, .host = "10.0.0.5", .port = 8554, .main_path = "live" };
    CHECK(disc_manual_addr(&m, &a, err, sizeof err) == DISC_OK && !strcmp(cam_s(&a), "rtsp://10.0.0.5:8554/live") &&
          !a.sub_path[0], "rtsp without user %s", cam_s(&a));
    /* A whole URL as a path: on the camera's host and port, its path
     * taken; the login never in it. */
    m = (disc_manual_t){ .kind = DISC_MANUAL_RTSP, .host = "10.0.0.6", .port = 10554, .user = "a", .pass = "b",
                         .main_path = "rtsp://10.0.0.6:10554/x?y=1", .sub_path = "/s" };
    CHECK(disc_manual_addr(&m, &a, err, sizeof err) == DISC_OK && !strcmp(cam_s(&a), "rtsp://a:b@10.0.0.6:10554/x?y=1") &&
          !strcmp(a.sub_path, "/s"), "a whole URL on its host %s %s (%s)", cam_s(&a), a.sub_path, err);
    /* Any login: as typed. */
    m = (disc_manual_t){ .kind = DISC_MANUAL_RTSP, .host = "10.0.0.5", .user = "u\"s:e@r", .main_path = "/m" };
    snprintf(m.pass, sizeof m.pass, "p@ss:w/o?r#d \"x\" \\y %%41 z");
    CHECK(disc_manual_addr(&m, &a, err, sizeof err) == DISC_OK && !strcmp(a.user, "u\"s:e@r") &&
          !strcmp(a.password, "p@ss:w/o?r#d \"x\" \\y %41 z") && !strcmp(a.path, "/m"), "any login: %s", err);
    static const disc_manual_t bad[] = {
        { .kind = DISC_MANUAL_NETIP, .host = "" },
        { .kind = DISC_MANUAL_NETIP, .host = "a b" },
        { .kind = DISC_MANUAL_NETIP, .host = "x@y" },
        { .kind = DISC_MANUAL_NETIP, .host = "10.0.0.1", .port = 70000 },
        { .kind = DISC_MANUAL_RTSP, .host = "10.0.0.1" },
        { .kind = DISC_MANUAL_RTSP, .host = "10.0.0.1", .main_path = "a b" },
        { .kind = DISC_MANUAL_RTSP, .host = "10.0.0.1", .main_path = "rtsp://u:p@10.0.0.1/x" },
        { .kind = DISC_MANUAL_RTSP, .host = "10.0.0.1", .main_path = "rtsp://10.0.0.2/x" },
        { .kind = 9, .host = "10.0.0.1" },
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i)
        CHECK(disc_manual_addr(&bad[i], &a, err, sizeof err) == DISC_EINVAL && !a.host[0] && !a.protocol[0],
              "bad manual %zu: %s", i, err);
    CHECK(disc_manual_port(DISC_MANUAL_NETIP) == 34567 && disc_manual_port(DISC_MANUAL_ONVIF) == 80 &&
          disc_manual_port(DISC_MANUAL_DAHUA) == 554 && disc_manual_port(DISC_MANUAL_RTSP) == 554 &&
          disc_manual_port(DISC_MANUAL_DAHUA_TCP) == 37777, "ports");
    CHECK(disc_manual_kind("DHIP") == DISC_MANUAL_DAHUA && disc_manual_kind("rtsp") == DISC_MANUAL_RTSP &&
          disc_manual_kind("dahua_tcp") == DISC_MANUAL_DAHUA_TCP &&
          !strcmp(disc_manual_name(DISC_MANUAL_DAHUA_TCP), "dahua_tcp") &&
          disc_manual_kind("x") < 0, "kinds");
    char codec[8];
    int w, h;
    a = cam_url("capture:0");
    CHECK(disc_test_addr(&a, 1, codec, &w, &h, err, sizeof err) == DISC_EINVAL, "a local input is no camera");
}

/* ---- editing a camera in the add window ------------------------------------------------- */

static void test_edit(void)
{
    char err[96] = "";
    /* "***" is the camera's stored password, whatever of it the edit changed. */
    cam_addr_t st = cam_url("netip://admin:se:cret@192.168.1.30:34567/?ch=0");
    disc_manual_t m = { .kind = DISC_MANUAL_NETIP, .host = "192.168.1.30", .user = "admin", .pass = "***",
                        .stored = 1 };
    CHECK(disc_manual_unredact(&m, &st, err, sizeof err) == 0 && !strcmp(m.pass, "se:cret"),
          "*** -> the stored password: %s", m.pass);
    m = (disc_manual_t){ .kind = DISC_MANUAL_RTSP, .host = "192.168.1.31", .port = 8554, .user = "admim", .pass = "***",
                         .stored = 1 };
    CHECK(disc_manual_unredact(&m, &st, err, sizeof err) == 0 && !strcmp(m.pass, "se:cret"),
          "another host, port, protocol, user: the stored password kept (%s)", m.pass);
    m = (disc_manual_t){ .kind = DISC_MANUAL_NETIP, .host = "192.168.1.31", .pass = "", .stored = 1 };
    CHECK(disc_manual_unredact(&m, &st, err, sizeof err) == 0 && !m.pass[0], "cleared: none");
    m = (disc_manual_t){ .kind = DISC_MANUAL_NETIP, .host = "192.168.1.31", .pass = "new", .stored = 1 };
    CHECK(disc_manual_unredact(&m, &st, err, sizeof err) == 0 && !strcmp(m.pass, "new"), "a typed password stays");
    st = cam_url("rtsp://cam/x");
    m = (disc_manual_t){ .kind = DISC_MANUAL_RTSP, .host = "CAM", .pass = "***", .stored = 1 };
    CHECK(disc_manual_unredact(&m, &st, err, sizeof err) == 0 && !m.pass[0], "none stored: none");

    /* In place: the address and login, the name, the rest kept. */
    static const char cams[] = "[{\"protocol\":\"rtsp\",\"host\":\"a\",\"path\":\"/x\",\"name\":\"A\","
                               "\"enabled\":false,\"events\":\"off\",\"record_sub\":\"on\",\"onvif_port\":80,"
                               "\"onvif_path\":\"/onvif/device_service\",\"snapshot_path\":\"/snap.jpg\"},"
                               "{\"protocol\":\"\"}]";
    cam_addr_t na = cam_url("netip://u:p@h/");
    char *t = disc_cameras_edit(cams, 1, &na, "B", 0);
    cJSON *arr = t ? cJSON_Parse(t) : NULL, *c = cJSON_GetArrayItem(arr, 0);
    CHECK(c && !strcmp(cJSON_GetObjectItem(c, "protocol")->valuestring, "netip") &&
          !strcmp(cJSON_GetObjectItem(c, "host")->valuestring, "h") &&
          !strcmp(cJSON_GetObjectItem(c, "password")->valuestring, "p") &&
          !strcmp(cJSON_GetObjectItem(c, "path")->valuestring, "") &&
          !strcmp(cJSON_GetObjectItem(c, "name")->valuestring, "B") &&
          cJSON_IsFalse(cJSON_GetObjectItem(c, "enabled")) &&
          !strcmp(cJSON_GetObjectItem(c, "events")->valuestring, "off") &&
          !strcmp(cJSON_GetObjectItem(c, "record_sub")->valuestring, "on") &&
          !strcmp(cJSON_GetObjectItem(c, "onvif_path")->valuestring, "/onvif/device_service") &&
          !strcmp(cJSON_GetObjectItem(c, "snapshot_path")->valuestring, "/snap.jpg") &&
          cJSON_GetArraySize(arr) == 2, "cameras_edit: %s", t);
    cJSON_Delete(arr);
    free(t);
    na.onvif_port = 8899;
    snprintf(na.onvif_path, sizeof na.onvif_path, "/onvif/device_service");
    t = disc_cameras_edit(cams, 1, NULL, "C", 0);
    CHECK(t && strstr(t, "\"host\":\"a\"") && strstr(t, "\"name\":\"C\"") && strstr(t, "\"onvif_port\":80"),
          "address kept: %s", t);
    free(t);
    t = disc_cameras_edit(cams, 1, &na, NULL, 1);
    CHECK(t && strstr(t, "\"onvif_port\":8899") && strstr(t, "\"name\":\"A\""), "ONVIF set as adding does: %s", t);
    free(t);
    CHECK(!disc_cameras_edit(cams, 2, &na, "", 0) && !disc_cameras_edit(cams, 3, NULL, "", 0) &&
          !disc_cameras_edit("{}", 1, NULL, "", 0), "cameras_edit: no camera there");
}

/* A device's channels in its GetProfiles answer: by video source, whatever
 * else is in the list; two to a channel where no source is named. */
#define PROF(tok, src) "<trt:Profiles fixed=\"true\" token=\"" tok "\"><tt:Name>" tok "</tt:Name>" \
    "<tt:VideoSourceConfiguration token=\"" src "\"><tt:SourceToken>" src "</tt:SourceToken>" \
    "</tt:VideoSourceConfiguration><tt:VideoEncoderConfiguration token=\"E" tok "\"/></trt:Profiles>"
static void test_onvif_channels(void)
{
    char tok[2][64];
    int nch = -1;
    /* A camera with three pictures and its sub-streams off: a profile each */
    static const char three[] = "<trt:GetProfilesResponse>" PROF("PROFILE_000", "V_SRC_000")
        PROF("PROFILE_002", "V_SRC_001") PROF("PROFILE_004", "V_SRC_002") "</trt:GetProfilesResponse>";
    CHECK(disc_onvif_channel_profiles(three, sizeof three - 1, 1, tok, &nch) == 1 && !strcmp(tok[0], "PROFILE_002") &&
          nch == 3, "channel 1 of three: %s, %d channels", tok[0], nch);
    CHECK(disc_onvif_channel_profiles(three, sizeof three - 1, 2, tok, NULL) == 1 && !strcmp(tok[0], "PROFILE_004"),
          "channel 2 of three: %s", tok[0]);
    CHECK(disc_onvif_channel_profiles(three, sizeof three - 1, 3, tok, NULL) == 0, "no channel 3");
    CHECK(disc_onvif_profile_of(three, sizeof three - 1, 2, "PROFILE_004") &&
          !disc_onvif_profile_of(three, sizeof three - 1, 2, "PROFILE_000"), "profile_of");
    /* Main and sub of one source, the sources interleaved */
    static const char mixed[] = "<x>" PROF("a", "S1") PROF("b", "S2") PROF("c", "S1") PROF("d", "S2") "</x>";
    CHECK(disc_onvif_channel_profiles(mixed, sizeof mixed - 1, 1, tok, &nch) == 2 && !strcmp(tok[0], "b") &&
          !strcmp(tok[1], "d") && nch == 2, "interleaved: %s %s, %d", tok[0], tok[1], nch);
    /* Media2's VideoSource */
    static const char m2[] = "<tr2:GetProfilesResponse><tr2:Profiles token=\"p0\"><tr2:Configurations>"
        "<tr2:VideoSource token=\"vs\"><tt:SourceToken>A</tt:SourceToken></tr2:VideoSource></tr2:Configurations>"
        "</tr2:Profiles><tr2:Profiles token=\"p1\"><tr2:Configurations><tr2:VideoSource token=\"vs2\">"
        "<tt:SourceToken>B</tt:SourceToken></tr2:VideoSource></tr2:Configurations></tr2:Profiles>"
        "</tr2:GetProfilesResponse>";
    CHECK(disc_onvif_channel_profiles(m2, sizeof m2 - 1, 1, tok, &nch) == 1 && !strcmp(tok[0], "p1") && nch == 2,
          "media2: %s, %d", tok[0], nch);
    /* No source named: two to a channel, in order */
    static const char bare[] = "<x><trt:Profiles token=\"1\"/><trt:Profiles token=\"2\"/><trt:Profiles token=\"3\"/>"
                               "</x>";
    /* by number, two to a channel; but a camera's three streams are one
     * channel when the device is asked how many it has */
    CHECK(disc_onvif_channel_profiles(bare, sizeof bare - 1, 1, tok, &nch) == 1 && !strcmp(tok[0], "3") && nch == 1,
          "positional: %s, %d", tok[0], nch);
    CHECK(disc_onvif_channel_profiles(bare, sizeof bare - 1, 0, tok, NULL) == 2 && !strcmp(tok[1], "2"),
          "positional channel 0");
    /* an overlong token is no token */
    char huge[600];
    const char *lt = "0123456789012345678901234567890123456789012345678901234567890123456789";
    snprintf(huge, sizeof huge, "<x>" PROF("%s", "S") "</x>", lt, lt, lt);
    CHECK(disc_onvif_channel_profiles(huge, strlen(huge), 0, tok, &nch) == 0, "overlong token: none, %d", nch);
    char src[64];
    CHECK(disc_onvif_channel_source(three, sizeof three - 1, 2, src, sizeof src) == 0 && !strcmp(src, "V_SRC_002"),
          "channel 2's source: %s", src);
    CHECK(disc_onvif_channel_source(bare, sizeof bare - 1, 0, src, sizeof src) < 0, "no source named");
    /* the tokens that say which channel an event is about */
    char mine[8][64], others[8][64];
    int nm, no;
    CHECK(disc_onvif_channel_tokens(three, sizeof three - 1, 1, mine, &nm, others, &no, 8) == 3 && nm == 3 &&
          !strcmp(mine[0], "PROFILE_002") && !strcmp(mine[1], "V_SRC_001") && no == 6,
          "channel 1's tokens: %d mine, %d others", nm, no);
}

int main(int argc, char **argv)
{
    g_data = argc > 1 ? argv[1] : "tests/data";
    test_netip();
    test_onvif();
    test_onvif_channels();
    test_dhip();
    test_devices();
    test_table();
    test_creds();
    test_manual();
    test_edit();
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
