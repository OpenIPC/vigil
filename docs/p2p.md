# P2P: Camex networks

A recorder behind a NAT (an LTE modem, a provider that gives no public
address, a router nobody may configure) cannot be reached from outside.
vigil joins [Camex](https://github.com/OpenIPC/camex) networks instead,
OpenIPC's own tunnel: the recorder connects out to a camex server, gets an
address in the network's tunnel, and everything else in that network (a
laptop, a phone with the Camex app, another recorder, cameras) reaches its
web page, API, RTSP and ONVIF servers at that address. A mesh network lets
the members talk directly through their NATs where they can.

## What vigild does

For each enabled entry of `p2p` (up to 8, [api.md](api.md) has the fields)
vigild runs a camex client:

```sh
camex --server-host=<server> --port=<port> --network=<name> \
      [--server-pubkey=<key>] [--name=<client_id>] [<options>]
```

- **Found** in `PATH` or `/usr/bin`, `/usr/sbin`, `/bin`, `/sbin`. Without
  it the entries are kept, and the page and the API say P2P is not
  available on this image. On OpenIPC firmware the `camex` package puts it
  there; the `vigil` package selects it.
- **Supervised**: a client that ends is started again after 2 s, 4 s, 8 s,
  … up to a minute, from 2 s again once it stayed up a minute. A changed
  entry is stopped (SIGTERM, SIGKILL after 5 s: camex takes its routes and
  interface down first) and started again; a rename alone, or a change to
  another entry, leaves it running. A disabled or removed entry is stopped,
  and all of them stop with vigild. One that a vigild before left running
  (its pid and start time in `/tmp/vigil-p2p-N.pid`) is stopped when
  vigild starts, if that pid is still a camex that started then; a pid
  reused by another process is left alone.
- **Watched**: its output goes to `/tmp/vigil-p2p-N.log` (emptied beyond
  64 KiB; camex also logs to syslog), read for its state: `connecting`,
  `connected` (`Tunnel up: tun0 10.151.232.12/16, …`: the interface and the
  address), `error` (camex's line, e.g. `Server … does not know this
  network`, or how it ended, and the seconds to the next start), `off`,
  `unavailable`; the client ID camex took (`camex 6.3.0, client
  9C6B004CE02D`), and the mesh peers it reports (`Mesh: peer CAM-b direct at
  …`, `… stays on the server`).
- Only where vigild manages the system (OpenIPC firmware): a client makes a
  TUN interface (`tun0`, `tun1`, … one per network, `CONFIG_TUN`) and
  routes.

`client_id` empty is camex's own choice: the MAC of the default route's
interface, kept in `/tmp/camex-id` until a reboot. The tunnel address
follows from the network and the client ID, so it stays the same across
restarts. Two entries may join one network only with different client IDs.

`options` passes more of camex's client options, and only these:
`--mtu`, `--transport` (`tcp` for networks that block UDP), `--keepalive`,
`--server-timeout`, `--network-selector`, `--create-network`, `--web-port`,
`--bind-dev`, `--verbose`.

## The network name

The network's name is its key: whoever knows it can join the network and
reach the recorder's servers through it. vigil keeps it like a password
([security.md](security.md)): sealed in `vigil.yaml`, `***` in the API and
on the page, kept when `***` is sent back.

camex takes the name only on its command line (there is no file or
environment variable for it); it overwrites it there with `x` as it parses
its options, so `ps` shows `--network=xxxxxxxx`. In the moment before, a
process reading `/proc/<pid>/cmdline` could see it; on the recorder every
process is root's, who can read `vigil.key` too. vigild logs neither the
name nor the command line.

Without `server_pubkey` the client trusts the key the server gives on first
contact and keeps it in `/etc/camex/known_servers` (vigild makes the
directory); with it, a server with
another key is refused. Give it when you can (camex's
[networks.md](https://github.com/OpenIPC/camex/blob/master/docs/networks.md#the-servers-key)).

## Setting up a server

On a Debian or Ubuntu host with a public address, camex's
[install.sh](https://github.com/OpenIPC/camex/blob/master/docs/install.md)
installs the server, its key and a network in one command:

```sh
curl -fsSL https://raw.githubusercontent.com/OpenIPC/camex/master/install.sh | sudo sh
```

It prints what the clients need: the server's address, the network's name
and the server's public key. Put them in Network > P2P > Add (Server,
Network name, Server key), or:

```sh
curl -u admin:pass -X POST http://<recorder>/api/v1/network/p2p \
     -d '{"name": "office", "server": "vpn.example.org", "network": "<name>", "server_pubkey": "<key>"}'
```

With `--domain`, nginx on the server opens each client's web page by its
client ID (`http://<client ID>.<domain>/`). For a mesh network, set
`mesh = yes` in its `[network …]` block on the server; the client needs
nothing more.

## Not done here

- **Who reaches what.** Inside the tunnel nothing is filtered: every member
  of the network reaches every server vigild runs (web, API, RTSP, ONVIF,
  NETIP) on the tunnel address, as on the LAN, behind their logins. The
  firmware's kernel has no netfilter; to keep members apart, set
  `client_isolation=yes` on the server.
- vigild does not tell its servers which interface to listen on: they
  listen on all of them, the tunnel's too.
