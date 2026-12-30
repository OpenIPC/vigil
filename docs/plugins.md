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
switched on in Network > Plugins (the page is there while a plugin is) or
through the [API](api.md#plugins).

A plugin runs as vigild does, as root. So the directory, `plugin.json` and
the program must belong to root (or vigild's own user) and be writable by
nobody else; otherwise the plugin is listed with the error and not run.
Installing one is trusting whoever wrote it.

## plugin.json

```json
{
  "api": 1,
  "name": "Test gate",
  "version": "1.0",
  "about": "Carries clients from its own port.",
  "program": "gate.py",
  "clients": true,
  "events": true,
  "fields": [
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
| `name`, `version`, `about` | Shown on its page. |
| `program` | A file in the plugin's directory. |
| `clients` | It brings clients: its page then has who may log in, and whether they may change anything. |
| `events` | It is told of the cameras' events. |
| `fields` | Its settings and states, up to 16, shown in this order. |
| `i18n` | Per language (`es`, `pt`, `ru`, `zh`) the English text and its translation: labels, hints, options, and the states and messages it sends. A text without one is shown as it is. |

A field has a `key` (up to 23), a `type`, a `label`, and where it applies a
`hint`, a `default`, and `show_if`, the key of a `bool` field that must be
on for this one to be shown. The types:

| `type` | |
|---|---|
| `bool` | A switch. |
| `text`, `password` | Up to `max` characters (127 at most). A password is shown to nobody; every plugin's settings are kept sealed ([security.md](security.md)). |
| `number` | `min`, `max`. |
| `list` | One of `options` (up to 8): `{"value", "label"}`. |
| `state` | A text the plugin sends; read only. |
| `button` | Tells the plugin it was pressed. |

There are no pictures, tables or lists of cameras among them yet.

## The program

It is started without arguments, with descriptor 3 a Unix socket
(`SOCK_SEQPACKET`) to vigild: one JSON object a packet, 16 KiB at most.
What it prints goes to `/tmp/vigil-plugin-<id>.log`, emptied past 64 KiB.

It ends when the socket does (vigild is gone), or at SIGTERM; after 3 s it
is killed. One that ends by itself is started again after 2 s, then 4 s, up
to a minute.

From vigild:

| `op` | |
|---|---|
| `settings` | First, and whenever they change: `settings` (each field's value as text, a switch `"1"` or `"0"`), `mac` (the first Ethernet interface's), `netip_port` (0: the NETIP server is off). |
| `event` | `event` (`motion`, `human`, `vehicle`, ..., the names of [the alarm rules](api.md#alarms)), `channel` (from 0), `active` (it starts, or ends), `time` (Unix time). |
| `button` | `key`. |

vigild never waits for a plugin: one that does not read loses packets.

To vigild:

| `op` | |
|---|---|
| `state` | `online`, `message` (why not, in a few words), `values` (its `state` fields' texts by key). |
| `client` | A client, its connection sent with the packet (`SCM_RIGHTS`): `service` (`netip`), `path` (`p2p`: straight from the client; `relay`: through someone else's server; anything else is shown as `remote`), `client` (its IPv4 address, empty when not known). |

## Clients

The connection a plugin hands over is any stream socket: the client's own
TCP connection where there is one (vigild then sends on it directly, with
nothing copied by the plugin), or one end of a socket pair whose other end
the plugin carries over its transport. It goes to the
[NETIP server](api.md#netip-server), which must be on.

vigild knows such a client for one from outside:

- Only the accounts chosen on the plugin's page may log in; none are at
  first.
- It may look and play, but change nothing (Ret 107) unless the page's
  switch allows it; then the account's own permissions decide.
- Wrong passwords lock out the address on that way (5), and the whole way
  after 20, whoever they come from. The local network is not affected.
- A stream is only claimed for a session that came the same way.
- The log, the accounts' sessions and the plugin's page name the way:
  `198.51.100.7 (Test gate relay)`.
- Switching the plugin off, or changing who may come in, ends its clients.

There is no limit on streams: every camera's main or sub-stream may be
watched at once, and the pictures are shared with the local viewers of the
same stream, not copied for each. A plugin may have 192 connections open.
