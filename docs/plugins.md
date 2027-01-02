# Plugins

A plugin is a program of its own that vigild runs and gives a place in the
menus. It can bring clients to the recorder over a transport vigil does not
know (a cloud, a tunnel of someone's own), and it can be told of the
cameras' events. It is no library loaded into vigild: what goes wrong in it
ends the plugin, not the recording.

vigil itself brings no plugin. `tests/plugin` is a small working one.

## Where they are

A plugin is a directory, named by its ID (small letters, digits, `-`, `_`;
up to 23), in

- `/usr/lib/vigil/plugins/` (a part of the firmware image), or
- `vigil-plugins/` beside the recordings on a disk the recorder records onto.

It holds `plugin.json` and the program it names. Up to 4 plugins are taken;
the directories are looked at every 10 s. A new one is **off** until it is
switched on in the list of Network > Plugins (there while a plugin is) or
through the [API](api.md#plugins).

The directory, `plugin.json` and the program must belong to root (or
vigild's own user) and be writable by nobody else; otherwise the plugin is
listed with the error and not run.

A plugin runs as `nobody`, without a way to more rights, unless its
`plugin.json` asks for `root`. So `nobody` must be able to read the
directory and run the program. It is also kept behind the recording: a
lower priority, the first to be ended by the kernel when the memory is
gone, and ended by vigild (and started again) when it uses more than its
`memory`. Still, installing one is trusting whoever wrote it: it can reach
the network, and what its rights and `events` give it.

## plugin.json

```json
{
  "api": 1,
  "name": "Test gate",
  "version": "1.0",
  "about": "Carries clients from its own port.",
  "program": "gate.py",
  "events": true,
  "permissions": [
    {"key": "in", "type": "clients", "label": "Access"},
    {"key": "loud", "type": "switch", "label": "Loudness"}
  ],
  "fields": [
    {"key": "me", "type": "qr", "label": "ID"},
    {"key": "gate", "type": "block", "label": "Gate"},
    {"key": "port", "type": "number", "label": "Port", "min": 1, "max": 65535, "default": 1},
    {"key": "address", "type": "state", "label": "Address"},
    {"key": "ping", "type": "button", "label": "Send a test"}
  ],
  "i18n": {"es": {"Port": "Puerto"}}
}
```

| Key | |
|---|---|
| `api` | `1`, this page's interface. |
| `name`, `version`, `about` | Shown in the list; `about` is what it is for, in a few words. |
| `program` | A file in the plugin's directory. |
| `root` | `true`: it runs as root. Only for what cannot be done otherwise. |
| `memory` | What it may use, MB: 4 to 256, 32 without it. |
| `events` | It is told of the cameras' events. |
| `permissions` | The rights it adds to the accounts, up to 4: [Rights](#rights). |
| `fields` | Its settings and states, up to 24, shown in this order. |
| `i18n` | Per language (`es`, `pt`, `ru`, `zh`) the English text and its translation: labels, hints, options, and the states and messages it sends. A text without one is shown as it is. |

A field has a `key` (up to 23), a `type`, a `label`, and where it applies a
`hint`, a `default`, a `placeholder` (shown grey in a `text`, `password` or
`number` left empty, such as `(default)`), and `show_if`, the key of a `bool` field that must be
on for this one to be shown (not for `qr` and `block`), and `permission`, the key of a `switch` of its
own `permissions` that an account needs to see and set it. The types:

| `type` | |
|---|---|
| `bool` | A switch. |
| `text`, `password` | Up to `max` characters (127 at most). A password is shown to nobody; every plugin's settings are kept sealed ([security.md](security.md)). |
| `number` | `min`, `max`. One with a `placeholder` may be left empty: the plugin gets an empty text. |
| `list` | One of `options` (up to 8): `{"value", "label"}`. |
| `state` | A text the plugin sends; read only. |
| `button` | Tells the plugin it was pressed. |
| `qr` | A `state` shown as a QR code, large at a click, with the text alone under it (up to 127 bytes; a longer one is not shown). The first one opens the page; the plugin's state is then said there only when something is wrong. |
| `block` | A heading; the fields after it stand under it. |

A plugin of the firmware image that has a `qr` field is run for a moment
while it is off, once, to say that field's text, so that the code is there
before anybody switches it on. It is told so (`"enabled": false`), may bring
no clients, and is ended after 10 s if it does not end itself. One on a disk
is not run before it is switched on.

There are no other pictures, tables or lists of cameras among them yet.

## Rights

What a plugin adds to the accounts is in its `permissions`, not in vigil:
each has a `key` (up to 20), a `label`, a `type` and a `default`, what an
account has until somebody sets it: `off`, `view` or `full` for `clients`,
`true` or `false` for a `switch`; off without one. The default is for
everyone, the admin group and the system account too.

| `type` | |
|---|---|
| `clients` | Who may come in through it: **Off**, **View only** or **Full** (then the account's own permissions decide). vigild asks for it at the login. One at most; a plugin without one brings no clients. |
| `switch` | A right of the plugin's own: the fields that name it are shown to and taken from those who have it only. |

They are given in Account > Groups, or through the
[API](api.md#plugins), to each group and to the system account (which only
itself can change, as its password). A plugin cannot ask for one of
vigil's own permissions, nor give any. They are kept in the accounts' file
as `plugins: "gate.in=view,gate.loud=full"`, also while the plugin is not
installed.

## The program

It is started without arguments, with descriptor 3 a Unix socket
(`SOCK_SEQPACKET`) to vigild: one JSON object a packet, 16 KiB at most.
What it prints goes to `/tmp/vigil-plugin-<id>.log`, emptied past 64 KiB.

It ends when the socket does (vigild is gone), or at SIGTERM; after 3 s it
is killed, with whatever it started. One that closes the socket is killed
after 3 s too. When its `plugin.json` changes it is started again, and its
clients end. One that ends by itself is started again after 2 s, then 4 s, up
to a minute.

From vigild:

| `op` | |
|---|---|
| `settings` | First, and whenever they change: `settings` (each field's value as text, a switch `"1"` or `"0"`), `mac` (the first Ethernet interface's), `netip_port` (0: the NETIP server is off), `enabled` (`false`: it is off, only its `qr` texts are asked for). |
| `event` | `event` (`motion`, `human`, `vehicle`, ..., the names of [the alarm rules](api.md#alarms)), `channel` (from 0), `active` (it starts, or ends), `time` (Unix time). |
| `button` | `key`. |

vigild never waits for a plugin: one that does not read loses packets.

To vigild:

| `op` | |
|---|---|
| `state` | `online`, `message` (why not, in a few words), `values` (its `state` and `qr` fields' texts by key; `{"text", "detail"}` where a part of it, an address, is not to be translated: shown as "text, detail"), `serial` (optional, and stays as it was when left out: the serial number the recorder goes by while the plugin is switched on, up to 32 letters, digits and `-`; the [NETIP server](api.md#netip-server) tells it to clients and in its answers to the LAN search, so that an app that knows the recorder by it finds it there too). |
| `client` | A client, its connection sent with the packet (`SCM_RIGHTS`): `service` (`netip`), `path` (`p2p`: straight from the client; `relay`: through someone else's server; anything else is shown as `remote`), `client` (its IPv4 address, empty when not known). |

## Clients

The connection a plugin hands over is any stream socket: the client's own
TCP connection where there is one (vigild then sends on it directly, with
nothing copied by the plugin), or one end of a socket pair whose other end
the plugin carries over its transport. It goes to the
[NETIP server](api.md#netip-server), which must be on.

vigild knows such a client for one from outside:

- Only accounts with the plugin's `clients` right may log in; who has it
  at first is the plugin's `default`.
- With View only it may look and play, but change nothing, move no camera
  and not talk (Ret 107); with Full the account's own permissions decide.
- An account without the right is refused before its password is looked
  at, which locks nobody out.
- Wrong passwords lock out the address on that way (5), and the whole way
  after 20, whoever they come from. The local network is not affected.
- A stream is only claimed for a session that came the same way.
- The log, the accounts' sessions and the plugin's page name the way:
  `198.51.100.7 (Test gate relay)`.
- Switching the plugin off ends its clients; a changed right, those of the
  accounts it changed for.

There is no limit on streams: every camera's main or sub-stream may be
watched at once, and the pictures are shared with the local viewers of the
same stream, not copied for each. A plugin may have 192 connections open.
