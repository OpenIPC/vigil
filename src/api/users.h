/* SPDX-License-Identifier: GPL-3.0-or-later */
/* users.h — vigil's own accounts: users in groups, groups with permissions.
 *
 * The file is api.users (default /etc/vigil.users.yaml, mode 0600), YAML
 * written by the schema engine like vigil.yaml, so it documents itself:
 *
 *   groups:
 *     - name: viewer
 *       live: true
 *       ...
 *   users:
 *     - name: anna
 *       group: viewer
 *       enabled: true
 *       password: "$6$...$..."       (crypt(3): the UI's, the web page's and the API's logins)
 *       password_enc: "enc:v1:..."   (the password, sealed: secret.h)
 *   system:
 *     password_enc: "enc:v1:..."     (the system account's, sealed)
 *     shadow: "..."                  (which shadow entry that was)
 *
 * The sealed password is what RTSP, ONVIF and NETIP clients are checked
 * against: they prove they know the password without sending it, each in
 * its own way (Digest's HA1, the WS-UsernameToken digest, Xiongmai's
 * hash), all made from it when they log in. It is written with every
 * password set through vigil; the system account's, whose password is
 * root's in the shadow file, also when it logs in with it (users_login),
 * and kept only while that shadow entry is the same. Like the hash, the
 * API never shows it. A file from an older vigild, with the password in
 * base64 ("onvif") or only its hashes ("digest", "netip_password"), is
 * read as it is: the base64 is sealed at once, the hashes keep working
 * until the user's next login with the password, which seals it.

 * Two groups always exist, whether the file has them or not: "admin"
 * (every permission; cannot be changed or deleted) and "user" (live view
 * and playback by default; editable, not deletable).
 *
 * Logging in (users_login): a user of the file, enabled, with the right
 * password, gets its group's permissions. The system account (api.user,
 * root, checked in api.shadow) always logs in with every permission, so
 * nobody can be locked out by the file; and "admin" is that account too
 * until a user named "admin" is created.
 *
 * Every function is thread-safe (one lock; the file is read again when it
 * changed on disk). The API (api.c, api_users.c) and the UI's bridge use
 * it; src/ui does not include it.
 */
#ifndef USERS_H
#define USERS_H

#include <stddef.h>

#define USERS_MAX       32
#define GROUPS_MAX      16
#define USERS_NAME_MAX  32              /* with the NUL */
#define USERS_PASS_MIN  4

/* Permissions, as bits. */
enum {
    PERM_LIVE     = 1u << 0,            /* live view, status, events */
    PERM_PLAYBACK = 1u << 1,            /* recordings */
    PERM_PTZ      = 1u << 2,            /* camera control */
    PERM_CAMERAS  = 1u << 3,            /* the camera list, discovery */
    PERM_STORAGE  = 1u << 4,            /* recording, disks, network storage */
    PERM_NETWORK  = 1u << 5,            /* network, DDNS, mail, alarm center */
    PERM_SYSTEM   = 1u << 6,            /* time, host name, the UI, the whole configuration */
    PERM_USERS    = 1u << 7,            /* accounts, and the API's own settings */
    PERM_REMOTE   = 1u << 8,            /* the zero channel: the screen and its mouse and keyboard */
    PERM_BACKUP   = 1u << 9,            /* copying recordings to a disk or share on the recorder */
    PERM_TALK     = 1u << 10,           /* talking to the cameras' speakers */
    PERM_N        = 11,
    PERM_ALL      = (1u << 11) - 1,
};

/* "live", "playback", "ptz", "cameras", "storage", "network", "system",
 * "users", "remote", "backup", "talk": bit i's name. */
extern const char *const users_perm_names[PERM_N];
/* The bit of a name, 0 if none. */
unsigned users_perm_bit(const char *name);

typedef struct {
    char     name[USERS_NAME_MAX];
    unsigned perms;
    int      builtin;                   /* admin or user */
    int      editable;                  /* not admin */
    int      members;                   /* users in it */
} users_group_t;

typedef struct {
    char name[USERS_NAME_MAX];
    char group[USERS_NAME_MAX];
    int  enabled;
    int  password_set;
} users_user_t;

typedef enum {
    USERS_OK = 0,
    USERS_EINVAL,                       /* a bad value: `field` and `msg` */
    USERS_ENOENT,                       /* no such user or group */
    USERS_EEXIST,                       /* the name is taken */
    USERS_EPROTECTED,                   /* a built-in group cannot be changed that way */
    USERS_EINUSE,                       /* a group that still has users */
    USERS_EIO,                          /* the file could not be read or written: msg */
} users_rc_t;

typedef struct {
    char field[16];                     /* "name", "group", "password", "permissions", "" */
    char msg[160];
} users_err_t;

/* The file now (api.users of the configuration in force); read again
 * when it changed. 0, or -1 when it exists and cannot be loaded (logged;
 * no user of the file can log in then, the system account still can). */
int users_reload(void);

/* Moves whenever the users or groups change (a write, or the file read
 * again): a UI list rebuilds when it does. */
unsigned users_generation(void);

struct stat;
/* The same version of an account file (the users file, the shadow file):
 * inode, size, and modification and change times to the nanosecond, so
 * that an edit within the second, in place and of the same length, is
 * still a change. */
int users_same_file(const struct stat *a, const struct stat *b);

/* SHA-256 of the file at `path` (zeros when there is none or it cannot be
 * read). */
void users_file_hash(const char *path, unsigned char h[32]);

/* Is `path`, as `now` (its stat), still the version `was` with contents
 * `was_hash`? The same stat to the nanosecond says so, and otherwise the
 * contents decide: the same file often comes back with another inode or
 * change time (a sysupgrade writes the overlay anew, jffs2 keeps whole
 * seconds only), which is no reason to sign anyone out, and an edit shows
 * in its contents, a new password's hash having a new salt. */
int users_same_version(const char *path, const struct stat *now, const struct stat *was,
                       const unsigned char was_hash[32]);

/* Every user / group, in file order (built-ins first for groups); returns
 * how many (at most `max`). */
int users_list(users_user_t *u, int max);
int users_groups(users_group_t *g, int max);

/* A new user; `group` NULL or "" is "user". */
users_rc_t users_add(const char *name, const char *group, const char *password, int enabled,
                     users_err_t *e);
/* Change a user: `group` NULL keeps it, `enabled` < 0 keeps it, `password`
 * NULL keeps it. */
users_rc_t users_update(const char *name, const char *group, int enabled, const char *password,
                        users_err_t *e);
users_rc_t users_delete(const char *name, users_err_t *e);

/* A new group (`create`) or new permissions for one. */
users_rc_t users_group_set(const char *name, unsigned perms, int create, users_err_t *e);
users_rc_t users_group_delete(const char *name, users_err_t *e);

/* What the plugins' rights are given to (docs/plugins.md, "Rights"): not
 * permissions of vigil's own, so not among the bits. What nobody has set
 * is as the plugin's plugin.json has it (`def`), for admin and the system
 * account too. `right` is "<plugin>.<key>"; one of a plugin that is gone
 * is kept. */
enum { RIGHT_OFF = 0, RIGHT_VIEW, RIGHT_FULL };     /* a switch: off or RIGHT_FULL */
#define USERS_RIGHT_MAX 48
/* Account `name`'s (its group's, or the system account's own); RIGHT_OFF
 * for one that is unknown or may not log in. */
int users_right(const char *name, const char *right, int def);
/* Group `group`'s; NULL: the system account's. */
int users_right_of(const char *group, const char *right, int def);
typedef struct {
    const char *group;                  /* NULL: the system account */
    const char *right;
    int         level;
} users_right_set_t;
/* All of them in one write, or none. */
users_rc_t users_rights_set(const users_right_set_t *s, int n, users_err_t *e);

/* Check a login. Returns 1 with `*perms`, 0 when the password is
 * wrong or the user unknown or disabled, -1 when it cannot be checked
 * (`why`, for the log: no shadow file, a locked account, ...). */
int users_login(const char *name, const char *pass, unsigned *perms, char *why, size_t cap);

/* `name` logs in as the system account (api.user, or "admin" while no
 * user has that name). */
int users_is_system(const char *name);

/* Set the system account's password: its hash into the shadow file
 * (api.shadow, replaced atomically; root's SSH and console password too),
 * and sealed into the users file for RTSP, ONVIF and NETIP. */
users_rc_t users_set_system_password(const char *password, users_err_t *e);

/* The realm of Digest logins (the RTSP server): a user's HA1 is
 * md5(name:USERS_REALM:password). */
#define USERS_REALM "vigil"

/* For a Digest login (RFC 2617): `name`'s HA1 (32 hex digits) and its
 * permissions. 1 when the user may log in and its HA1 is known; 0 when
 * not (unknown, disabled, no password); -1 when it may but its password
 * is not known: not sealed (a user from an older file that has not logged
 * in since, the system account after passwd) or not readable (no key). */
int users_digest(const char *name, char ha1[33], unsigned *perms);
/* Check a login whose password the client proves it knows without
 * sending it (ONVIF's WS-UsernameToken digest, HTTP Digest): `check`
 * gets the password and says whether the client's proof fits it (1).
 * Returns as users_login: 1 with `*perms`, 0 refused, -1 cannot be
 * checked (`why`: the password is not known, as for users_digest). */
int users_login_with(const char *name, int (*check)(const char *pass, void *ctx), void *ctx, unsigned *perms,
                     char *why, size_t cap);

/* A login from a NETIP client (src/api/netip_srv.c), which sends only
 * Xiongmai's 8-character hash of the password (md5_sofia), never the
 * password: checked against the hash of the sealed password. -1 with
 * `why` when that is not known, as for users_digest. */
int users_login_netip(const char *name, const char *xm, unsigned *perms, char *why, size_t cap);

/* A crypt(3) hash of `pass` with a fresh random salt: SHA-512, else
 * SHA-256, else MD5, whichever the C library has. 0, -1, or -2 when the
 * kernel's random numbers are not ready yet (secret_random). */
int users_hash(const char *pass, char *out, size_t cap);

/* ---- configuration exports (src/api/backup.c) -------------------------------------
 * A password on its way into or out of an export, as config.h's
 * config_secret_fn: `in` into `out`, "" to leave it out; 0, or -1. */
typedef int (*users_secret_fn)(void *ctx, const char *aad, const char *in, char *out, size_t cap);

/* The accounts as the YAML of an export: the groups, the users (name,
 * group, enabled) and, with `fn`, each user's password (opened with
 * vigil.key, passed through `fn`, which seals it with the export's key)
 * and the system account's while vigil knows it and it is still root's
 * in the shadow file. No crypt(3) hash goes out: an import makes new
 * ones from the passwords. malloc'd, or NULL with `err`; the counts of
 * users, of passwords included and whether root's is. */
char *users_export_text(users_secret_fn fn, void *ctx, int *n_users, int *n_pass, int *root, char *err,
                        size_t cap);

/* An export's accounts read and made ready to replace this board's: each
 * password opened through `fn`, then hashed and sealed with this board's
 * key; `acct` is the system account the export names (api.user). Nothing
 * changes until users_import_commit. NULL with `err`. */
typedef struct users_import users_import_t;
users_import_t *users_import_prepare(const char *text, size_t len, users_secret_fn fn, void *ctx,
                                     const char *acct, char *err, size_t cap);
void        users_import_info(const users_import_t *im, int *n_users, int *n_pass, int *n_groups, int *root);
/* User `i`'s name (NULL past the last) and whether it has a password. */
const char *users_import_user(const users_import_t *im, int i, int *has_pass);
/* The system account's password the export carries ("" none): for
 * users_set_system_password once committed. */
const char *users_import_root(const users_import_t *im);
/* Replace the users file with the import (an invalid one is kept as .bad). */
users_rc_t  users_import_commit(users_import_t *im, users_err_t *e);
void        users_import_free(users_import_t *im);

/* No users, the built-in groups as they come (a reset of vigil's settings). */
users_rc_t users_reset(users_err_t *e);

#endif /* USERS_H */
