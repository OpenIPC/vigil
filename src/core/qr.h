/* SPDX-License-Identifier: GPL-3.0-or-later */
/* qr.h — a short text as a QR code (ISO/IEC 18004: byte mode, error
 * correction M, versions 1 to 8), for the screen and the web to draw. */
#ifndef QR_H
#define QR_H

#include <stdint.h>

#define QR_MAX   49                     /* version 8's side, modules */
#define QR_CHARS 152                    /* what it holds */

/* `text`'s code: its side, m[y * side + x] 1 where dark; no margin (four
 * light modules around it are the drawer's). 0: empty or too long. */
int qr_encode(const char *text, uint8_t m[QR_MAX * QR_MAX]);

#endif /* QR_H */
