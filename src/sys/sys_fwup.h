/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sys_fwup.h — OpenIPC firmware as sysupgrade sees it: the build that
 * runs, what a release archive holds, what the build index (the
 * manifest) offers this board, and how far a running sysupgrade has got
 * (docs/management.md, "Firmware upgrade").
 *
 * No state and no threads: mgmt_fw.c runs an upgrade with these. Every
 * file is read under the root and every command goes through sys.h, so
 * test_sys runs it all on a fake system with real archives.
 *
 * The rules are sysupgrade's own (OpenIPC/firmware
 * general/overlay/usr/sbin/sysupgrade), restated where vigild has to
 * know the answer before sysupgrade runs:
 *
 *   the SoC     the images are named for the first token of
 *               BUILD_PLATFORM (ssr621q_lite -> ssr621q), U-Boot's `soc`
 *               on images older than BUILD_PLATFORM; the manifest's
 *               @alias records rename a retired SoC.
 *   archives    openipc.<soc>-nor-<variant>[-split].tgz: firmware.bin.<soc>
 *               (the split NOR layout: a uImage, then the squashfs at the
 *               next 64 KiB) or uImage.<soc> and rootfs.squashfs.<soc>,
 *               each with a .md5sum.
 *   manifest    https://openipc.github.io/{firmware,builder}/manifest.flat:
 *               "build platform flash size url" rows, "@channel name
 *               build" and "@alias chip model".
 */
#ifndef SYS_FWUP_H
#define SYS_FWUP_H

#include <stddef.h>
#include <time.h>

/* Where vigild keeps what an upgrade needs (an upload, a download, the
 * sysupgrade log): RAM, gone at the reboot. */
#define FW_DIR       "/tmp/vigil-fwup"
#define FW_LOCK      "/tmp/sysupgrade.lock"     /* sysupgrade's, with its pid */
#define FW_HISTORY   "/etc/sysupgrade.history"
#define FW_MAX_BYTES (24ull << 20)              /* no release archive is larger (16 MiB NOR) */

typedef struct {
    char      id[64];               /* BUILD_ID: nightly-20261127-11d097c, local-...; "" */
    char      version[64];          /* GITHUB_VERSION: "master+11d097c, 2026-11-27" */
    char      platform[48];         /* BUILD_PLATFORM: ssr621q_lite */
    char      option[16];           /* BUILD_OPTION: lite */
    char      openipc[24];          /* OPENIPC_VERSION */
    char      soc[24];              /* what the images are named for */
    long long stamp;                /* TIME_STAMP, 0 */
} fw_build_t;

/* An os-release file's text into `b` (fields it lacks stay ""). 0 when
 * it names a build at all (BUILD_ID or BUILD_PLATFORM), else -1. */
int  fw_release_parse(const char *text, fw_build_t *b);
/* The build running: /etc/os-release, and U-Boot's soc when it names
 * no platform. */
void fw_current(fw_build_t *b);
/* The date in a build id (nightly-20261127-11d097c, local-20261127-x):
 * midnight UTC of that day, 0 when it has none. */
time_t fw_id_date(const char *id);

/* ---- the manifest ---------------------------------------------------------------------- */

#define FW_OFFERS 20

typedef struct {
    char               id[64];
    char               flash[12];   /* "nor_split", "nor" */
    unsigned long long size;        /* of the archive */
    char               url[256];
} fw_offer_t;

typedef struct {
    char       key[48];             /* the platform looked up: ssr621q_lite */
    int        to_ultimate;         /* a lite build whose SoC is built ultimate only: its ultimate offered */
    char       nightly[64], latest[64];    /* the channels' builds, "" */
    int        n;                   /* this platform's builds, newest first */
    fw_offer_t b[FW_OFFERS];
    int        more;                /* builds past FW_OFFERS */
    int        listed;              /* the running build is one of them (all of them, not only b[]) */
} fw_index_t;

/* The manifest's URL for this build: $MANIFEST_URL, else the firmware
 * repository's for a stock build (<soc>_lite/_ultimate/_neo), builder's
 * for the rest, as sysupgrade chooses. */
void fw_manifest_url(const fw_build_t *cur, char *out, size_t cap);
/* Whether the manifest or an archive may be fetched from `url`: https://
 * only (curl checks the server's certificate), and file:// as well when
 * `local` (the index itself a file MANIFEST_URL names: a copy on this
 * system, the tests). Nothing checks an archive's origin beyond TLS:
 * OpenIPC's releases are not signed (docs/management.md). */
int  fw_url_ok(const char *url, int local);
/* The fetched manifest at `path` (under the root), for `cur`'s platform.
 * Per build the split NOR package is taken when listed, the plain one
 * otherwise (sysupgrade's own preference on a NOR board). 0, or -1 when
 * it cannot be read or is not a manifest (`err`). */
int  fw_manifest_read(const char *path, const fw_build_t *cur, fw_index_t *x, char *err, size_t cap);
/* The offer for `what`: a channel ("nightly", "latest") or a build id;
 * NULL when none. */
const fw_offer_t *fw_index_pick(const fw_index_t *x, const char *what);

/* ---- where a download goes, and the RAM it needs ------------------------------------------- */

/* sysupgrade unpacks the archive's image into /tmp (RAM) while vigild
 * still runs (--vigil); short of memory it stops vigild first, so
 * vigild's own resident memory counts as room when `knows_vigil`. The
 * archive itself goes to the recording disk when that has room (`disk_free`
 * >= size + FW_DISK_SPARE; -1 no disk), else into /tmp beside the
 * unpacked image. All sizes in bytes, -1 not known. 1 with *on_disk set
 * (the place), or 0 with `err` (what is short). */
#define FW_DISK_SPARE (16ull << 20)
int fw_dl_place(unsigned long long size, long long disk_free, long long tmp_free, long long mem_avail,
                long long self_rss, int knows_vigil, int *on_disk, char *err, size_t cap);
/* vigild's resident memory (VmRSS), or -1. */
long long fw_self_rss(void);

/* ---- archives ---------------------------------------------------------------------------- */

typedef struct {
    char               name[64];    /* "./" dropped */
    char               member[72];  /* as the archive lists it */
    unsigned long long size;
    char               md5[33];     /* from its .md5sum, "" when none */
} fw_image_t;

typedef struct {
    unsigned long long bytes;       /* the archive's own size */
    long long          mtime;       /* of its first image, from the listing; 0 */
    int                combined;    /* firmware.bin.<soc>: the split NOR image */
    char               soc[24];     /* the images are named for */
    int                n;
    fw_image_t         img[2];      /* firmware.bin, or uImage and rootfs.squashfs */
    /* fw_archive_check: */
    char               kernel[33];  /* the uImage's name: "Linux-4.9.84-ssr621q" */
    long long          kernel_time; /* its timestamp (build time) */
    fw_build_t         to;          /* the image's os-release, when it could be read */
    char               to_note[96]; /* else why not */
} fw_archive_t;

/* What the archive at `path` (absolute, under the root) holds, from its
 * listing: images for `soc` and their checksum files. Reading the
 * listing decompresses the whole archive, so a truncated or corrupt one
 * fails here. 0, or -1 with `err` ("for ssc335: this recorder is an
 * ssr621q", "no .md5sum for ...", "not a gzip archive", ...). */
int fw_archive_list(const char *path, const char *soc, fw_archive_t *a, char *err, size_t cap);
/* The images' checksums against their .md5sum files, the kernel's
 * header, and the build in its rootfs (the squashfs copied to FW_DIR and
 * its os-release read out of it, fw_squashfs_read, when RAM allows: else
 * to_note says why not, and the upgrade goes on without knowing it, as
 * sysupgrade's own look does). 0, or -1 with `err`. */
int fw_archive_check(const char *path, fw_archive_t *a, char *err, size_t cap);

/* File `path` (absolute, symlinks followed) out of the squashfs image at
 * `img` (under the root), without mounting it: its first `cap` - 1 bytes,
 * NUL-terminated. Its length, or -1 with `why`. xz-compressed images only
 * (the blocks go through xzcat). */
long fw_squashfs_read(const char *img, const char *path, char *out, size_t cap, char *why, size_t wcap);

/* ---- archives on disks -------------------------------------------------------------------- */

#define FW_FILES 32

typedef struct {
    char               path[192];
    unsigned long long size;
    long long          mtime;
    char               soc[24];     /* named for it ("openipc.<soc>-..."), "" */
    int                ours;        /* named for this recorder's SoC */
} fw_file_t;

/* *.tgz files in the directories mounted under /mnt (and one level
 * below them) that look like release archives: named openipc.<soc>-...
 * or <soc>_..., ours first. How many (<= max); *others: other .tgz
 * files seen. */
int fw_find_archives(const char *soc, fw_file_t *out, int max, int *others);

/* ---- sysupgrade's progress ------------------------------------------------------------------ */

enum {
    FW_SU_NONE, FW_SU_START, FW_SU_SERVICES, FW_SU_DOWNLOAD, FW_SU_UNPACK, FW_SU_VERIFY, FW_SU_TRANSITION,
    FW_SU_PIVOT, FW_SU_KERNEL, FW_SU_ROOTFS, FW_SU_FIRMWARE, FW_SU_SETTINGS, FW_SU_WRITTEN, FW_SU_REBOOT,
};

typedef struct {
    int  stage;                     /* FW_SU_* reached */
    int  percent;                   /* of sysupgrade's run, 0..100 */
    int  write_pct;                 /* the write's own percent (flashcp, ubiupdatevol), -1 */
    char text[160];                 /* what it is doing, in its words */
    int  failed;                    /* it said it gave up */
    char error[256];
    char to[96];                    /* its "TO:" line */
    int  wrote;                     /* the flash was touched */
    char last[160];                 /* the last line it printed */
} fw_su_t;

/* One line of sysupgrade's output (colour codes and \r are dealt with
 * here) into `p`. */
void fw_su_line(fw_su_t *p, const char *line);
/* Every line of the log at `path` (under the root) from the start. */
void fw_su_log(const char *path, fw_su_t *p);
/* The stage in words: "unpacking", "writing the firmware", ... */
const char *fw_su_stage_name(int stage);

/* ---- the system -------------------------------------------------------------------------------- */

/* MemAvailable, bytes (-1 unknown); the room left in the filesystem
 * holding `dir`, bytes (-1). */
long long fw_mem_available(void);
long long fw_fs_free(const char *dir);

/* sysupgrade's lock: the pid that holds it while that is alive, 0 when
 * there is none or it is stale. */
int fw_lock_pid(void);

#define FW_HIST 8
typedef struct {
    char when[24];                  /* 2026-11-27T21:50:00Z */
    char from[64], to[96], door[8];
} fw_hist_t;
/* The upgrades sysupgrade recorded, newest first. */
int fw_history(fw_hist_t *out, int max);

#endif /* SYS_FWUP_H */
