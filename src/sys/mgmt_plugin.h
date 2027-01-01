/* SPDX-License-Identifier: GPL-3.0-or-later */
/* mgmt_plugin.h — plugins (docs/plugins.md): programs of their own that
 * vigild finds, starts, watches and talks to over a socket.
 *
 * A plugin is a directory with a plugin.json (what it is, its settings
 * and what it shows) and a program: in /usr/lib/vigil/plugins, or in
 * vigil-plugins beside the recordings on a disk this recorder records
 * onto. Neither it nor its directory may be writable by others than root
 * (or vigild's own user): it runs as vigild does.
 *
 * Its thread starts each one that is enabled (vigil.yaml's plugins), and
 * again when it ends, after a pause that doubles. The program's
 * descriptor 3 is a SOCK_SEQPACKET socket: a JSON object a packet, both
 * ways. Through it the plugin gets its settings, the cameras' events (if
 * it asked for them) and its buttons' presses, and gives its state and
 * the connections of clients it carries, a descriptor each. Only a
 * program vigild started has such a socket, so what it brings is known
 * to come from outside (netip_origin_t), whatever it says. */
#ifndef MGMT_PLUGIN_H
#define MGMT_PLUGIN_H

#include <stddef.h>

#include "config.h"

#define PLUGIN_FIELDS   24
#define PLUGIN_OPTIONS  8
#define PLUGIN_VALUE    128
#define PLUGIN_RIGHTS   4
#define PLUGIN_ROOT     "/usr/lib/vigil/plugins"
#define PLUGIN_DISK_DIR "vigil-plugins"
#define PLUGIN_API      1           /* plugin.json's "api" */

typedef enum {
    PLUGIN_F_BOOL = 0, PLUGIN_F_TEXT, PLUGIN_F_PASSWORD, PLUGIN_F_NUMBER, PLUGIN_F_LIST,
    PLUGIN_F_STATE,                 /* shown, not set: the plugin says it */
    PLUGIN_F_BUTTON,
    PLUGIN_F_QR,                    /* a state, shown as a QR code and as text; also while it is off */
    PLUGIN_F_BLOCK,                 /* a heading: the fields after it are its own */
} plugin_ftype_t;

const char *plugin_ftype_name(plugin_ftype_t t);    /* "bool", "text", ... */

typedef struct {
    char           key[24];
    plugin_ftype_t type;
    char           label[64], hint[160];    /* in the language asked for */
    char           empty[48];               /* shown in it while it is empty; with one a number may be left empty */
    int            min, max;                /* a number's range; a text's longest */
    char           def[PLUGIN_VALUE];
    char           show_if[24];             /* shown while this switch is on; "" always */
    char           right[24];               /* a switch right of its own that it takes to see and set; "" none */
    int            right_def;               /* ... its level where none is set (users.h's RIGHT_*) */
    int            n_opt;
    struct { char value[32], label[48]; } opt[PLUGIN_OPTIONS];
    char           value[PLUGIN_VALUE];     /* as set ("***" for a password there is), or the state */
} plugin_field_t;

typedef enum {
    PLUGIN_OFF = 0,
    PLUGIN_MISSING,                 /* set up, and not installed now */
    PLUGIN_STARTING,
    PLUGIN_OFFLINE,                 /* runs, and says it does not reach its service */
    PLUGIN_ONLINE,
    PLUGIN_ERROR,                   /* ended, or cannot be started: `message` */
} plugin_state_t;

const char *plugin_state_name(plugin_state_t s);

typedef struct {
    char           id[24], name[48], version[16], about[200];
    int            enabled;
    plugin_state_t state;
    char           message[160];
    int            pid, restarts, retry_in;
    int            remote;          /* it brings clients */
    int            n_fields;
    plugin_field_t field[PLUGIN_FIELDS];
} mgmt_plugin_t;

/* The plugins installed or set up, at most `max`: their count. Texts in
 * `lang` ("en", "ru", ...; NULL: English). */
int mgmt_plugins(mgmt_plugin_t *out, int max, const char *lang);

/* The rights the installed plugins bring, for the accounts to give
 * (users.h): "<plugin>.<key>". One of `clients` says who comes in through
 * the plugin, vigild asks for it at their login; a switch is the
 * plugin's own, asked for at its fields. */
typedef struct {
    char id[48], plugin[48], label[64];     /* in the language asked for */
    int  clients;                           /* off, view, full; else off and on */
    int  def;                               /* what it is until set: users.h's RIGHT_* */
} mgmt_right_t;
int mgmt_plugin_rights(mgmt_right_t *out, int max, const char *lang);

/* How many are installed or set up. */
int mgmt_plugin_count(void);

/* Change plugin `id`'s entry: what is NULL (or < 0) stays. `n` of its
 * own settings by key, as texts ("1"/"0" a switch, "***" keeps a
 * password). Errors at the setting's key. */
typedef struct {
    int         enabled;            /* -1: as it is */
    int         n;
    const char *key[PLUGIN_FIELDS], *value[PLUGIN_FIELDS];
} mgmt_plugin_set_t;
config_rc_t mgmt_plugin_save(const char *id, const mgmt_plugin_set_t *s, schema_errors_t *errs);

/* Press its button `key`. 0, or -1: no such button, or it does not run. */
int mgmt_plugin_press(const char *id, const char *key);

/* Who takes the clients a plugin brings (netip_srv.h; main.c sets them,
 * before mgmt_start). `take` owns `fd` when it returns 0; `drop` closes
 * every connection of plugin `slot` (it stopped). */
typedef struct {
    int         slot;               /* 1 .. CONFIG_PLUGINS */
    const char *plugin;             /* its name, English */
    const char *path;               /* "p2p", "relay" or "remote" */
    const char *client;             /* an IPv4 address, or "" unknown */
    const char *right;              /* "<plugin>.<key>": who may (users.h) */
    int         right_def;
} plugin_client_t;
typedef struct {
    int  (*take)(int fd, const plugin_client_t *c);
    void (*drop)(int slot);
    int  (*port)(void);             /* the NETIP server's, 0 while it is off */
    void (*recheck)(void);          /* called often: the accounts' rights may have changed */
    void (*serial)(const char *sn); /* the serial number a plugin gives the recorder; "": its own */
} plugin_hooks_t;
void mgmt_plugin_hooks(const plugin_hooks_t *h);

/* vigild started as `vigild PLUGIN_EXEC <root 0|1> <MB> <program>`, by
 * itself: gives up root (unless 1), takes its limits and becomes the
 * plugin. Returns, with an exit status, only when it cannot. */
#define PLUGIN_EXEC "--run-plugin"
int mgmt_plugin_exec(int argc, char **argv);

int  mgmt_plugin_init(void);
void mgmt_plugin_shutdown(void);

/* Tests: the pauses before a start again, ms (0 keeps one). */
void mgmt_plugin_set_backoff(int first_ms, int max_ms, int reset_ms);

#endif /* MGMT_PLUGIN_H */
