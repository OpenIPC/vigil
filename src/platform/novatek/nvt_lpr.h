/* SPDX-License-Identifier: GPL-3.0-or-later */
/* nvt_lpr.h — the plate networks on the NA51103 CNN engine (nvt_lpr.c):
 * OpenIPC/nvtnpu-models' spotter, STN and recognizer, run through
 * nvt_net.h for the reader in src/platform/lpr. */
#ifndef NVT_LPR_H
#define NVT_LPR_H

#include "lpr_run.h"

/* The plate set to read with, whole: the one chosen (models.plates), else
 * the first whole set installed, found where models_path finds its manifest
 * and read from that directory alone (models.h). 1 with its files and their
 * directory, or 0 (saying what is missing when `log`). */
int nvt_lpr_files(int log, char *dir, size_t cap, LprFiles *out);

/* The networks of `f` (in `dir`) loaded into HDAL memory and the reader on
 * them; NULL, saying why. The engine must be open (nvt_engine_open). Under
 * the look lock. */
LprReader *nvt_lpr_open(const char *dir, const LprFiles *f);

#endif /* NVT_LPR_H */
