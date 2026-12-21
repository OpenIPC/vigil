/* SPDX-License-Identifier: GPL-3.0-or-later */
/* aac_enc.c — PCM to AAC-LC (aac_enc.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "aac_enc.h"
#include "audio_fmt.h"

#ifdef VIGIL_HAVE_VOAAC
#include <vo-aacenc/cmnMemory.h>
#include <vo-aacenc/voAAC.h>
#endif

/* ---- silence ----------------------------------------------------------------------- */

/* ISO 14496-3 4.4.2.1 raw_data_block: an SCE (mono) or a CPE without a
 * common window (stereo), each channel stream with global_gain 0 and an
 * ics_info of a long window with max_sfb 0 (no sections, no scale
 * factors, no spectral data), no pulse, TNS or gain control; then
 * ID_END, the byte filled with zeros. Mono: id_syn_ele 000, tag 0000,
 * global_gain 8 bits, ics_info 0 00 0 000000 0, pulse/tns/gain 0 0 0,
 * then 111: 32 bits. Stereo: 001, tag, common_window 0, the channel
 * stream twice (22 bits each), 111: 55 bits. Constant: the pushes'
 * threads share them (test_core checks them, ffmpeg decodes them). */
static const uint8_t k_silent_mono[] = { 0x00, 0x00, 0x00, 0x07 };
static const uint8_t k_silent_stereo[] = { 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0E };

size_t aac_silent(unsigned channels, const uint8_t **out)
{
    if (channels == 1) {
        *out = k_silent_mono;
        return sizeof k_silent_mono;
    }
    if (channels == 2) {
        *out = k_silent_stereo;
        return sizeof k_silent_stereo;
    }
    return 0;
}

/* ---- the encoder ------------------------------------------------------------------- */

#ifdef VIGIL_HAVE_VOAAC

struct aac_enc {
    VO_AUDIO_CODECAPI api;
    VO_HANDLE h;
    unsigned  rate, channels;
    int16_t   pcm[AAC_FRAME * 2];
    size_t    have;                         /* samples per channel in pcm */
    uint64_t  done;                         /* samples per channel encoded */
    uint8_t   out[AAC_FRAME * 2 * 2];       /* an access unit is less than its PCM */
};

int aac_enc_available(void) { return 1; }

aac_enc_t *aac_enc_open(unsigned rate, unsigned channels, unsigned bitrate, char *err, size_t cap)
{
    if ((channels != 1 && channels != 2) || aac_rate_index(rate) < 0 || rate < 8000 || rate > 48000) {
        snprintf(err, cap, "AAC: %u Hz with %u channels is not encoded", rate, channels);
        return NULL;
    }
    aac_enc_t *e = calloc(1, sizeof *e);
    if (!e) {
        snprintf(err, cap, "out of memory");
        return NULL;
    }
    e->rate = rate;
    e->channels = channels;
    voGetAACEncAPI(&e->api);
    /* Its allocations through the library's own operator (plain malloc):
     * Init refuses to start without one. */
    static VO_MEM_OPERATOR mem = { .Alloc = cmnMemAlloc, .Free = cmnMemFree, .Set = cmnMemSet,
                                   .Copy = cmnMemCopy, .Check = cmnMemCheck, .Compare = cmnMemCompare,
                                   .Move = cmnMemMove };
    VO_CODEC_INIT_USERDATA ud = { .memflag = VO_IMF_USERMEMOPERATOR, .memData = &mem };
    if (e->api.Init(&e->h, VO_AUDIO_CodingAAC, &ud) != VO_ERR_NONE) {
        free(e);
        snprintf(err, cap, "AAC: the encoder will not start");
        return NULL;
    }
    /* vo-aacenc takes up to 6 bits per sample and channel; a camera's 8
     * kHz mono at 64 kbit/s is more than it allows. */
    unsigned most = 6 * rate * channels;
    AACENC_PARAM p = { .sampleRate = (int)rate, .bitRate = (int)(bitrate < most ? bitrate : most),
                       .nChannels = (short)channels, .adtsUsed = 0 };
    if (e->api.SetParam(e->h, VO_PID_AAC_ENCPARAM, &p) != VO_ERR_NONE) {
        e->api.Uninit(e->h);
        free(e);
        snprintf(err, cap, "AAC: the encoder refuses %u Hz, %u channels, %u bit/s", rate, channels, p.bitRate);
        return NULL;
    }
    return e;
}

void aac_enc_close(aac_enc_t *e)
{
    if (!e) return;
    e->api.Uninit(e->h);
    free(e);
}

void aac_enc_asc(const aac_enc_t *e, uint8_t asc[2]) { aac_asc_make(2, e->rate, e->channels, asc); }

int aac_enc_push(aac_enc_t *e, const int16_t *pcm, size_t frames, aac_out_fn fn, void *user)
{
    while (frames) {
        size_t k = AAC_FRAME - e->have;
        if (k > frames) k = frames;
        memcpy(e->pcm + e->have * e->channels, pcm, k * e->channels * sizeof *pcm);
        e->have += k;
        pcm += k * e->channels;
        frames -= k;
        if (e->have < AAC_FRAME) break;
        VO_CODECBUFFER in = { .Buffer = (VO_PBYTE)e->pcm, .Length = AAC_FRAME * e->channels * 2 };
        VO_CODECBUFFER out = { .Buffer = e->out, .Length = sizeof e->out };
        VO_AUDIO_OUTPUTINFO info;
        memset(&info, 0, sizeof info);
        e->api.SetInputData(e->h, &in);
        VO_U32 rc = e->api.GetOutputData(e->h, &out, &info);
        e->have = 0;
        if (rc != VO_ERR_NONE) return -1;
        if (out.Length) fn(user, e->out, out.Length, e->done);
        e->done += AAC_FRAME;
    }
    return 0;
}

#else

struct aac_enc {
    int unused;
};

int aac_enc_available(void) { return 0; }

aac_enc_t *aac_enc_open(unsigned rate, unsigned channels, unsigned bitrate, char *err, size_t cap)
{
    (void)rate;
    (void)channels;
    (void)bitrate;
    snprintf(err, cap, "this build has no AAC encoder (vo-aacenc)");
    return NULL;
}

void aac_enc_close(aac_enc_t *e) { (void)e; }

void aac_enc_asc(const aac_enc_t *e, uint8_t asc[2])
{
    (void)e;
    asc[0] = asc[1] = 0;
}

int aac_enc_push(aac_enc_t *e, const int16_t *pcm, size_t frames, aac_out_fn fn, void *user)
{
    (void)e;
    (void)pcm;
    (void)frames;
    (void)fn;
    (void)user;
    return -1;
}

#endif
