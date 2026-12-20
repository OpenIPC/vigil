/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sstar_decmem — what a SigmaStar infinity2m decoder takes of the media
 * heap (MMA), by picture size and codec: the figures
 * src/platform/sigmastar keeps for the recorder's Mode (hal_mode.h,
 * hal_mem_budget; docs/platforms/sigmastar.md, "Video memory").
 *
 *   sstar_decmem h265:main.es:3840x2160:1920x1080:1 [h264:sub.es:800x448:416x240:1 ...]
 *
 * Built with the SigmaStar toolchain against the headers and libraries a
 * sigmastar build of vigild takes (SIGMASTAR_INCLUDE_DIR, SIGMASTAR_LIB_DIR):
 *   arm-...-gcc -O2 -I$SIGMASTAR_INCLUDE_DIR sstar_decmem.c \
 *       -L$SIGMASTAR_LIB_DIR -lmi_vdec -lmi_sys -lmi_common -ldl -lpthread -o sstar_decmem
 *
 * Each argument is one decoder: its codec, an Annex B file that starts
 * with a keyframe, the picture's size, the size it outputs (what vigild
 * asks for a tile: the tile's, about; 0x0 the picture's) and its
 * reference pictures. Opened as hal_sigmastar.c's vdec_make opens a
 * channel's (frame mode, the bitstream buffer buf_for gives, preview
 * display mode, an output port depth of 0 and 4 as grab_depth sets it),
 * on MI_VDEC channels from 31 down so that they are not vigild's, and fed
 * the file's access units (again from the start at its end) until four
 * output pictures are held, as many as the port's queue gives (the
 * display holds them so when it is bound). mi_vdec allocates the frame
 * buffers only then. After each, the heap's free bytes and its chunks by
 * owner are printed, the pictures still held: the difference is that
 * decoder's. Stop vigild first, or its decoders opening and closing show
 * in the figures. Decoders stay open until the end: they add up.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "mi_common_datatype.h"
#include "mi_sys.h"
#include "mi_vdec.h"

#define MMA_PROC "/proc/mi_modules/mi_sys_mma/mma_heap_name0"
#define MAX      16

/* The heap's free bytes, and its chunks in use summed by owner. */
static long long heap(int print)
{
    FILE *f = fopen(MMA_PROC, "r");
    if (!f) return -1;
    char line[256], name[64], task[64];
    unsigned long long base, len, avail = 0, off, clen;
    int used;
    long long r = -1;
    struct { char t[64]; unsigned long long b; int n; } own[48];
    int n_own = 0;
    while (fgets(line, sizeof line, f)) {
        if (r < 0 && sscanf(line, " %63s %llx %llx %llx", name, &base, &len, &avail) == 4 && !strncmp(name, "mma_heap", 8))
            r = (long long)avail;
        else if (sscanf(line, " %llx %llx %d %63s", &off, &clen, &used, task) == 4 && used && clen != len) {
            int i = 0;
            while (i < n_own && strcmp(own[i].t, task)) ++i;
            if (i == n_own && n_own < 48) {
                snprintf(own[n_own].t, sizeof own[0].t, "%s", task);
                own[n_own].b = 0;
                own[n_own++].n = 0;
            }
            if (i < n_own) {
                own[i].b += clen;
                own[i].n++;
            }
        }
    }
    fclose(f);
    if (print)
        for (int i = 0; i < n_own; ++i) printf("    %-16s %3d chunks %8llu KiB\n", own[i].t, own[i].n, own[i].b >> 10);
    return r;
}

static unsigned buf_for(unsigned w, unsigned h)
{
    unsigned long long px = (unsigned long long)w * h;
    return px > 2592 * 1944 ? 4u << 20 : px > 1920 * 1088 ? 2u << 20 : px > 720 * 576 ? 1u << 20 : 512u << 10;
}

/* The next access unit of an Annex B buffer from `at`: up to the next VCL
 * NAL unit that starts a picture after one was seen, or a parameter set
 * after a picture. */
static size_t au_next(const unsigned char *d, size_t n, size_t at, int h265)
{
    int vcl = 0;
    for (size_t i = at; i + 4 < n; ++i) {
        if (d[i] || d[i + 1] || d[i + 2] != 1) continue;
        size_t s = i > at && !d[i - 1] ? i - 1 : i;
        unsigned char hb = d[i + 3];
        int t = h265 ? (hb >> 1) & 0x3f : hb & 0x1f;
        int is_vcl = h265 ? t < 32 : t >= 1 && t <= 5;
        int first = i + 5 < n && (h265 ? d[i + 5] & 0x80 : d[i + 4] & 0x80);
        if (is_vcl) {
            if (vcl && first) return s;
            vcl = 1;
        } else if (vcl && (h265 ? t >= 32 && t <= 35 : t >= 6 && t <= 9)) {
            return s;
        }
        i += 2;
    }
    return n;
}

static long ms_since(const struct timespec *t)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - t->tv_sec) * 1000L + (now.tv_nsec - t->tv_nsec) / 1000000L;
}

int main(int argc, char **argv)
{
    if (argc < 2 || argc - 1 > MAX) {
        fprintf(stderr, "usage: %s codec:file:WxH:OWxOH:refs ...\n", argv[0]);
        return 2;
    }
    if (MI_SYS_Init() != MI_SUCCESS) {
        fprintf(stderr, "MI_SYS_Init failed\n");
        return 1;
    }
    long long before = heap(0), last = before;
    printf("free before: %lld KiB\n", before >> 10);
    heap(1);
    int ids[MAX], n = 0;
    for (int a = 1; a < argc; ++a) {
        char codec[8], file[200];
        unsigned w, h, ow, oh, refs;
        if (sscanf(argv[a], "%7[^:]:%199[^:]:%ux%u:%ux%u:%u", codec, file, &w, &h, &ow, &oh, &refs) != 7) {
            fprintf(stderr, "%s: codec:file:WxH:OWxOH:refs\n", argv[a]);
            break;
        }
        int h265 = !strcmp(codec, "h265");
        FILE *f = fopen(file, "rb");
        if (!f) {
            perror(file);
            break;
        }
        fseek(f, 0, SEEK_END);
        size_t len = (size_t)ftell(f);
        rewind(f);
        unsigned char *d = malloc(len);
        if (!d || fread(d, 1, len, f) != len) {
            fclose(f);
            free(d);
            break;
        }
        fclose(f);
        int id = 31 - n;
        MI_VDEC_ChnAttr_t ca;
        memset(&ca, 0, sizeof ca);
        ca.eCodecType = h265 ? E_MI_VDEC_CODEC_TYPE_H265 : E_MI_VDEC_CODEC_TYPE_H264;
        ca.u32BufSize = buf_for(w, h);
        ca.u32PicWidth = w;
        ca.u32PicHeight = h;
        ca.eVideoMode = E_MI_VDEC_VIDEO_MODE_FRAME;
        ca.eDpbBufMode = E_MI_VDEC_DPB_MODE_NORMAL;
        ca.stVdecVideoAttr.u32RefFrameNum = refs;
        MI_S32 rc = MI_VDEC_CreateChn(id, &ca);
        if (rc != MI_SUCCESS) {
            printf("%s: MI_VDEC_CreateChn(%d) 0x%x\n", argv[a], id, rc);
            free(d);
            break;
        }
        ids[n++] = id;
        MI_VDEC_SetDisplayMode(id, E_MI_VDEC_DISPLAY_MODE_PREVIEW);
        MI_VDEC_StartChn(id);
        MI_VDEC_OutputPortAttr_t oa;
        memset(&oa, 0, sizeof oa);
        oa.u16Width = ow ? ow : w;
        oa.u16Height = oh ? oh : h;
        int scaled = MI_VDEC_SetOutputPortAttr(id, &oa) == MI_SUCCESS;
        MI_SYS_ChnPort_t p;
        memset(&p, 0, sizeof p);
        p.eModId = E_MI_MODULE_ID_VDEC;
        p.u32ChnId = id;
        /* the user given all four (vigild's depth 0 and 4, the display holding them instead) */
        MI_SYS_SetChnOutputPortDepth(&p, 4, 4);
        long long made = heap(0);
        int pics = 0, sent = 0;
        MI_SYS_BUF_HANDLE held[4];
        size_t at = 0;
        struct timespec t0;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        while (pics < 4 && ms_since(&t0) < 5000) {
            if (at >= len) at = 0;
            {
                size_t e = au_next(d, len, at, h265);
                MI_VDEC_VideoStream_t s;
                memset(&s, 0, sizeof s);
                s.pu8Addr = d + at;
                s.u32Len = (MI_U32)(e - at);
                s.u64PTS = (MI_U64)sent * 40000;
                s.bEndOfFrame = 1;
                if (MI_VDEC_SendStream(id, &s, 100) == MI_SUCCESS) {
                    at = e;
                    ++sent;
                }
            }
            MI_SYS_BufInfo_t bi;
            MI_SYS_BUF_HANDLE hb;
            memset(&bi, 0, sizeof bi);
            if (MI_SYS_ChnOutputPortGetBuf(&p, &bi, &hb) == MI_SUCCESS) {
                held[pics++] = hb;
            } else {
                struct timespec nap = { 0, 10 * 1000000 };
                nanosleep(&nap, NULL);
            }
        }
        free(d);
        long long now = heap(0);
        for (int i = 0; i < pics; ++i) MI_SYS_ChnOutputPortPutBuf(held[i]);
        /* no user depth from here: its pictures no longer queue for a user
         * that takes none, which stalled the next decoder's (0 pictures) */
        MI_SYS_SetChnOutputPortDepth(&p, 0, 4);
        printf("%s (vdec %d, %s output): %d AUs sent, %d pictures held; created %lld KiB, decoding %lld KiB more, "
               "this decoder %lld KiB\n", argv[a], id, scaled ? "scaled" : "full-size", sent, pics,
               (last - made) >> 10, (made - now) >> 10, (last - now) >> 10);
        heap(1);
        last = now;
    }
    printf("all %d: %lld KiB\n", n, (before - last) >> 10);
    for (int i = 0; i < n; ++i) {
        MI_VDEC_StopChn(ids[i]);
        MI_VDEC_DestroyChn(ids[i]);
    }
    printf("free after: %lld KiB\n", heap(0) >> 10);
    MI_SYS_Exit();
    return 0;
}
