# Credentials

Every password vigil keeps is in one of three files, and every one that
vigil has to give back to someone, or work from later, is **sealed**:
encrypted with AES-256-GCM under one key that lives in a file of its own.

| What | File | Kept as |
|---|---|---|
| The cameras' passwords (`cameras[].password`) | `/etc/vigil.yaml` | sealed: `password: "enc:v1:…"`; never written into a URL |
| `smtp.password`, `ddns.password`, `telegram.token`, `hooks[].token`, `nas[].password`, `p2p[].network` (a Camex network's name is its key), `plugins[].settings` (whole) | `/etc/vigil.yaml` | sealed: `password: "enc:v1:…"`, `network: "enc:v1:…"` |
| vigil's users' passwords | `/etc/vigil.users.yaml` (`api.users`) | a `crypt(3)` hash (`password`) **and** sealed (`password_enc`) |
| The system account's (`root`) password | `/etc/shadow` (`api.shadow`), and `/etc/vigil.users.yaml` | a `crypt(3)` hash in the shadow file; sealed in the users file's `system` section |
| The key | `/etc/vigil.key` (beside the configuration file: `dirname(-f)/vigil.key`) | 64 hex digits, mode 0600 |

All three vigil files are mode 0600, written atomically (a new file, synced,
renamed over the old one). The Wi-Fi passphrase and the LTE settings are not
in vigil's files: they are written where the firmware keeps them
([management.md](management.md)), as the firmware's own tools would.

## The key

`vigil.key` is 32 random bytes from the kernel (`getrandom`), written the
first time a password is sealed (a password set, a login whose password is
kept for RTSP, ONVIF and NETIP, `vigild -w`), mode 0600, never replaced. One found readable by others (copied back
with `cp`, restored from an archive) is made 0600 again when vigild owns
it, and logged otherwise. A key file that is there but unusable (not 64
hex digits) is left alone and logged; nothing new can be sealed until it is
fixed or removed.

A sealed value is `enc:v1:` and the base64 of a fresh 12-byte nonce, the
ciphertext and GCM's 16-byte tag. The field it belongs to is the cipher's
additional data — `config:cameras[0].password`, `config:smtp.password`,
`users:anna.password`, `users:system:root.password` — so a value copied
into another field, another user or another camera's place does not open
there. (A camera's password in an older file, sealed inside its URL, is
opened under its old name, `config:cameras[0].url`, when the file is
converted: [api.md](api.md#the-configuration-file).) The cipher is mbedTLS's (`libmbedcrypto`, already on OpenIPC
images); `src/core/secret.c`.

### Random numbers just after power-on

Until the kernel's random pool is initialised (on a board without a
hardware generator, the first seconds to minutes after power-on) the
bytes `/dev/urandom` gives may be predictable, and Linux logs
`random: vigild: uninitialized urandom read`. vigild never takes those
for anything that has to stay secret (`src/core/vg_random.c`):

- **The key, the nonces and salts of sealing and of exports** wait for the
  pool. vigild's start does not: the key is made at the first sealing, not
  at start-up. A save that seals (a password set on the screen, through the
  API or the web page) waits up to 5 s for the pool and is otherwise
  refused with "no random numbers yet (the system has just started): try
  again in a moment"; nothing is sealed with weaker bytes. Passwords found
  in the clear in `vigil.yaml` at start-up are sealed as soon as the pool
  is ready, by a thread that waits for it; a login's password kept for
  RTSP, ONVIF and NETIP, and an older users file's, at a later login or
  start.
- **Session tokens and ids, and the nonces a server checks** (the web
  page's session, NETIP session ids, the RTSP server's and ONVIF's Digest
  nonces) never wait: until the pool is ready a login is refused and asked
  to come back (`503` with `Retry-After: 5` from the web page, RTSP and
  ONVIF; NETIP's login answer `101`, after which XM clients log in again).
- **Values that only have to differ** (message ids, RTP SSRCs, the RTSP
  server's session ids, which only that connection's requests name, the
  nonces vigild sends cameras as a client, the API's login cache key) take
  the kernel's bytes when it has them and a mix of the clocks before that.

On a kernel or C library without `getrandom` (before Linux 3.17), the
pool counts as ready once `/dev/random` is readable, and the bytes come
from `/dev/urandom`.

## What it protects, and what it does not

**Protected:** a copy of the configuration or the users file on its own.
Backups, files attached to a support request or
pasted into a forum, a file left on a USB stick, the `.bad` copy of an
invalid file: without `vigil.key` none of them gives a password away.
**Keep the key out of backups** — copy `vigil.yaml` and
`vigil.users.yaml`, not `vigil.key` — or the backup carries everything.
vigil's own export never contains the key (below).
The HTTP API never returns a password, a hash or a sealed value
(`"***"` for a set password, `"password_set": true` for users); passwords
never appear in vigild's log. A camera edited with its password left as
`***` keeps it whatever else changed, its address too
([api.md](api.md#camera-passwords)): the stored password then goes to the
new address. Only a user with the `cameras` permission can do that, who
can set the camera's address and login anyway. A test of the edit before
it is saved (`POST /api/v1/devices/test` with `stored`) sends the stored
password to the address being tested, as the Save would: the same user,
the same permission, the operator's own choice of host.

A Camex network's name reaches its camex client on the command line, the
only way camex takes it; camex overwrites it there with `x` as it starts.
In that moment `ps` could read it, but on the recorder every process is
root's, who can read `vigil.key` anyway ([p2p.md](p2p.md#the-network-name)).

**Not protected:** anyone with root on the board, or a dump of its flash.
The SoCs vigil runs on have no secure key storage, so the key sits on the
same filesystem as what it seals; whoever can read `/etc/vigil.key` can
open every sealed value, and whoever is root can also read vigild's memory,
where the passwords are in the clear while it runs (the cameras need
them). The sealing keeps passwords out of the copies, not away from the
board's owner.

Two weaker spots remain by design: an XM client logs in with an
8-character hash of the password that is as good as the password on this
board's NETIP server, and HTTP Basic (the API, ONVIF's `PasswordText`) and
the web interface's login form send the password itself; all of them cross
the network unencrypted (vigild's web servers have no TLS yet). Use them on
a trusted network.

## One password, every protocol

The clients that never send the password each prove they know it in their
own way, and vigil works out the same proof from the sealed password when
they log in:

| Server | The client sends | vigil compares with |
|---|---|---|
| RTSP, ONVIF's HTTP Digest | Digest, `md5(md5(user:vigil:password):nonce:…)` | the same, from the opened password |
| ONVIF, WS-UsernameToken `PasswordDigest` | `base64(sha1(nonce + created + password))` | the same |
| NETIP (CMS, XMEye) | XM's 8-character hash of the password, wrapped with the recorder's key when it encrypts | `md5_sofia` of the opened password |
| The API, the web page, the screen, ONVIF `PasswordText` / Basic | the password | the `crypt(3)` hash (nothing opened) |

So a password set through the API or the on-screen settings works on every
server at once, and after any number of restarts.

**The system account.** `root`'s password is the board's console and SSH
login, in `/etc/shadow`. Set through vigil — `PUT /api/v1/users/root
{"password": "…"}` by `root` itself, or Account → Users → *System account
password* on the screen, which asks for the current one — vigild writes
the new SHA-512 hash into the shadow file (atomically, its mode and owner
kept) and seals the password into the users file's `system` section,
together with which shadow entry it belongs to (an MD5 of the hash there).
A password changed elsewhere (`passwd` over SSH) no longer matches that
entry: the sealed copy is not used, and RTSP, ONVIF and NETIP refuse
`root` (the log says why) until `root` logs in once with the new password
to the API, the web page or the screen, which seals it again.

**From outside.** A plugin ([plugins.md](plugins.md)) may bring NETIP
clients over a cloud or a tunnel. NETIP's hash is short and unsalted,
and the connection is encrypted only when the client does it, which the
servers between could prevent or undo (below): whoever runs them can read
it. So such a client is never taken for one of the
local network: only accounts given that right (Account > Groups) may log
in through it, it changes nothing unless that is allowed, and guesses
lock out that way alone. Give it an account of its own with a long
password and only the rights it needs.

## NETIP encryption

XM's clients can encrypt their login and requests, and vigil's NETIP server
does it as an XM camera does (`src/core/netip_crypt.c`). Network → Ports →
*NETIP encryption* (`netip_server.encryption`):

- `enable` (the default): a client that asks is given a key and encrypts;
  one that does not logs in as before.
- `force`: only encrypted logins; a clear one gets `Ret 124` before its
  password is looked at. Clients without it stay out: python-dvr, vigil's
  own NETIP source (another vigil recording from this one), older CMS.
- `disable`: clients are told there is none.

The recorder makes an RSA-1024 key each time vigild starts, in memory only;
for the first moments, until it is made, clients are told there is no
encryption. The client wraps the user name, the password's hash and an
AES-128 key of its own with it, and the bodies of the messages after the
login go both ways as AES-128-CBC.

What it is worth, all of it the protocol's own choice:

- It hides the hash, the settings and the alarms from someone who listens.
- It does not prove that the recorder is the recorder: someone who can
  change the traffic can answer "no encryption" to an `enable` client, or
  give a key of their own to any.
- RSA-1024 is short, the IV is all zeros and nothing detects a changed body.
- **Video and sound are never encrypted**, nor are recordings played back or
  downloaded.

A login that does not open with the key is answered and counted as a wrong
password, so a recorded one cannot be opened by trying variations of it and
watching the answers: five, and the address is locked out. After an
encrypted login a request in the clear is refused (`Ret 124`). For
anything beyond a network you trust, use a VPN.

## Migration

Nothing is to be done by hand:

- **vigil.yaml** from an older vigild, or with a password typed in by
  hand: the passwords in the clear are sealed as vigild loads the file,
  which it rewrites at once (logged: "N password(s) found in the clear,
  sealed").
- **Users with an ONVIF key** (`onvif:`, the password base64-encoded, from
  vigild versions that kept it while the ONVIF server was on): sealed into
  `password_enc` as the file is read; `onvif`, `digest` and
  `netip_password` are dropped from the file then.
- **Users with only the hashes** (`digest`, `netip_password`): those keep
  working for RTSP and NETIP; ONVIF's digests need the password itself.
  The user's next login with the password (API, web page, screen) seals
  it, and the old fields go.
- **The system account's old hashes** (`system.digest`, `admin_digest`,
  `netip_password`): the same, until `root`'s next login.

## Without the key

If `vigil.key` is lost (deleted, the configuration copied to another
board, a restore that left it out), vigild starts all the same and logs
which values it cannot open: those cameras connect without a password
(and fail to log in), those mail, DDNS and storage passwords are empty,
and those users cannot log in over RTSP, ONVIF or NETIP ("the stored
password of 'anna' cannot be read"). A new key is made for what is sealed
next. The values that did not open stay in the files as they were, sealed,
through any number of saves of other settings, so putting the old key back
(in place of the new one) brings them back; a password set again replaces
its old value. Set the cameras' and services' passwords again; users and `root`
need only log in once to the API, the web page or the screen (their
`crypt(3)` hashes are not sealed), or have their passwords set again.
Moving a recorder's whole configuration to a new board is what the
configuration export is for (below); copying the files by hand means
moving `vigil.key` with them.

## Configuration export

Operation → Configuration and `POST /api/v1/system/config/export`
([management.md](management.md#configuration-export-import-factory-reset))
make one file of the configuration. It never holds `vigil.key`, a
password in the clear or a `crypt(3)` hash:

- **With a password** (the default): the user types one (at least 4
  characters). vigild derives a key from it with **PBKDF2-HMAC-SHA256**
  (mbedTLS; Argon2 is not in mbedTLS), a random 16-byte salt and as many
  iterations as take about one second on the recorder (measured at
  export, at least 100 000; the manifest records them, and an import
  accepts 1 000 to 10 000 000). Every password is opened with `vigil.key`
  and sealed with that key: `enc:p1:` and the base64 of a 12-byte nonce,
  the ciphertext and the 16-byte tag, AES-256-GCM, the field's path as
  additional data (the same paths as above, `system:wifi.password` for the
  Wi-Fi passphrase). The manifest has `check`, the text `vigil-config`
  sealed for `export:check`, which tells a wrong password at once, and
  `files_sealed`, the files' SHA-256 sealed for `export:files`, so a file
  changed since (and its checksum with it) is refused as changed, not
  read. `enc:p1:` values are never opened with `vigil.key`: an export's
  `vigil.yaml` copied to `/etc` by hand does not pass for the board's own.
- **Without a password**: the passwords are left out; the import says
  which must be entered again. The files' SHA-256 still catch a damaged
  file, but nothing stops an edited one: keep it as you would the
  settings themselves.

On import every password is opened with the export's key and sealed with
**this board's** `vigil.key`; users get new `crypt(3)` hashes from their
passwords, root's goes to `/etc/shadow` through the same path as setting
it on the Account page. A recorder with another key takes an export as
well as the one that made it.

The export's protection is the password's: PBKDF2 slows guessing to about
a guess a second on the recorder, much faster on a PC's or a GPU's. Use
one that is not guessable, and keep it apart from the file.

A reset of vigil's settings makes a new `vigil.key`: whatever was sealed
with the old one is gone with the settings.
