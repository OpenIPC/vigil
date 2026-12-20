/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vc8kd.h — the XM8536D's VeriSilicon VC8000D decoder through
 * openxiongmai's open_h265d (/dev/h265d): one run decodes one picture from
 * a register image (vc8kd.c). */
#ifndef VC8KD_H
#define VC8KD_H

#include <stdint.h>

#define VC8KD_REGS 437              /* a run's register image: swreg0..436 */

/* The run's mode (swreg3 [31:27]) and the client type a core is reserved
 * for (VeriSilicon's DWL client types, which open_h265d matches against
 * what the core has). */
/* H.264 runs in mode 15 (High 10), which takes 8-bit streams too: on an
 * NBD88X09S-KL (core 0x80017030, build 0x1f52) a mode 0 run hung the core
 * until a reboot. */
#define VC8KD_MODE_H264 15
#define VC8KD_MODE_HEVC 12

typedef struct {
    uint32_t id;                    /* swreg0: 0x8001xxxx on the XM8536D */
    uint32_t build;                 /* swreg309, the hardware build */
} vc8kd_info_t;

/* /dev/h265d opened and the core identified: 0, or -1 (no module). */
int  vc8kd_open(vc8kd_info_t *info);
void vc8kd_close(void);

/* Whether the open core's post-processor is at swreg384 (the XM8536E's,
 * ID 0x9001xxxx) rather than at swreg320 (the XM8536D's, 0x8001xxxx). */
int  vc8kd_pp_at384(void);

/* One run of the image in `regs` (swreg1 is written last, with DEC_E),
 * waited for and its registers read back into `regs`: 0 when the core
 * says the picture is done, -1 when it ran into an error, the stream ran
 * out or nothing came back in the driver's 2 s (all logged, rate-limited).
 * One caller at a time. */
int  vc8kd_run(uint32_t regs[VC8KD_REGS]);

#endif /* VC8KD_H */
