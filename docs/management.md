# Management: network, storage, system, accounts, firmware

The main menu's MANAGEMENT row opens the recorder's settings: **Network**,
**Storage**, **System** and **Account** (CAMERA is the camera list,
[ui.md](ui.md)); the OPERATION card has the firmware upgrade. Most of them change the operating system rather than
vigild: the interfaces, the clock, the host name, the disks. vigild does
that the way OpenIPC firmware does it, so the firmware's init scripts, its
web UI and a person at the shell keep agreeing with what vigild wrote.
The same actions are in the HTTP API ([api.md](api.md#management)).

## What does what

| Page | Item | State | How |
|---|---|---|---|
| Network | Ethernet | works | Every wired port with its aliases and VLANs, and Wi-Fi's and LTE's interface, in one tree with address, mode and link; of the one chosen DHCP or static address, netmask, gateway, two DNS servers, MTU, the link's speed (Auto, or one of those the port has), MAC. On the screen a change is made at once; the web asks whether to have it undone unless the recorder is opened at the new address within 120 s ([below](#an-interfaces-stanza)). Tagged VLANs, up to 8, each with DHCP or an address of its own ([below](#vlans)). |
| | Wi-Fi | works | A USB adapter is recognised by its USB id even before its driver is loaded, with the firmware profile that loads it; joining sets `wlandev`, `wlanssid` and `wlanpass`, loads the driver the firmware's way and brings wlan0 up. Scan with `iw`. Without an adapter the page says so. |
| | LTE | detection | USB modems by their USB id (and the profile of `/etc/wireless/modem` that names them, or by their driver), "Use this profile" sets `wlandev` for the next boot; a modem's network interface and its state once the firmware has brought it up. |
| | Ports | works | The web server's (`web.listen`, 80), the API's (`api.listen`, 8080), ONVIF's (`onvif_server.port`, 8899) and NETIP's (`netip_server.port`, 34567) ports, moved at once when saved, each saying why when it does not listen; the RTSP port (554) kept for a server vigild does not have yet, said so on the page. No two on one port; a port that is taken is refused with the reason. |
| | DDNS | works | dyndns2 (Dyn and compatibles), No-IP, freedns.afraid.org, or a custom URL, every N minutes, through curl. freedns.afraid.org: the account's user name and password (its API's list gives the host's update key; an IPv4 record), or no user and the host's update key (the part after the `?` of its Direct URL) as the password; "Updated" and "has not changed" are success. The key is never logged or shown. |
| | UPnP | stored | The settings are kept; vigild has no UPnP client yet. |
| | SMTP | works | A test mail; trouble (disk full, recording failed, a camera offline) mailed, at most one mail per 10 minutes, through curl. A camera event's snapshots mailed as attachments when `snapshot.mail` is on ([Snapshots](#snapshots)); no page sets that yet. |
| | Telegram | works | A bot (`telegram`: its token from @BotFather, sealed; chats by id or `@channel`) sends the alarms whose rule has Telegram on: the alarm's line as text, or as the caption of a picture of the camera taken as it starts (`telegram.photo`), then a clip of its recording (`telegram.clip` s from the start, `record.pre_s` before it) once that is on the disk, its sub-stream when recorded, as a video (or a file when Telegram will not show it). Only what is recorded can go: a rule with Record on, or a schedule that records then. "Send test message" with the saved settings; the last message's outcome on the page. Through curl, the token on its stdin. Not verified against Telegram's servers yet. |
| | Webhooks | works | HTTP requests the alarm rules send (`hooks[]`, at most 8): each a name, a URL and a body with placeholders (`{camera}`, `{name}`, `{event}`, `{state}`, ...), GET, POST or PUT, a bearer token or basic authentication (sealed), a picture of the camera as a form, the alarm's end too. A list with each hook's last request; Edit, Test (a request with state `test`), Remove; an alarm rule picks one, or all ([api.md](api.md#webhooks)). |
| | Alarm center | works | Every event POSTed as JSON to `http://server:port/path`, and a heartbeat. |
| | QoS | works | DSCP marking of vigild's own packets (`qos`): off, standard (RFC 4594: video AF41, management CS2, cameras AF41, alarms AF21) or custom values 0..63 per class; applied at once. Other programs (sshd, ntpd) are not marked: the firmware's kernel has no netfilter, so no iptables `DSCP` target. |
| | LLDP | works | IEEE 802.1AB (`lldp`, off by default): this recorder announced on its wired Ethernet interfaces that are up (or those listed), every `lldp.interval` s (30) with a TTL of 4 times that: chassis ID the interface's MAC, port ID its name, the host name, `vigil <version> NVR, Linux ...`, capabilities station, the IPv4 management address; a new address or host name goes out at once, and turning it off (or an interface going) sends the shutdown frame so the switch forgets it at once. The neighbours heard (switches, phones, other devices) are listed with their name, port and its description, 802.1 port VLAN, management address and capabilities, kept for their TTL. Raw Ethernet frames need root; without it each interface says so. Not verified against a real switch yet. |
| | RTMP | works | The cameras' streams pushed to RTMP servers, up to 8 (`rtmp_push`, [rtmp.md](rtmp.md)): each a channel's main or sub-stream as the camera sends it, to `rtmp://` or `rtmps://` (the certificate checked), the stream key sealed; the sound as AAC (the camera's, encoded from G.711 or Opus where needed; silence; none); connected again with growing pauses, only a changed entry restarted; its state, what it sends, the rate, frames dropped for a slow network. Pushed to ffmpeg in the tests; not tried against YouTube from a board yet. |
| | P2P | works | Camex networks joined, up to 8 (`p2p`, [p2p.md](p2p.md)): a camex client each, supervised by vigild (started again with growing pauses, only a changed entry restarted), with its state, tunnel address and mesh peers. Needs camex on the image (the firmware's `camex` package, selected by `vigil`); without it the page says so. |
| | Plugins | works on a PC; no board yet | Programs of their own that bring clients from outside or take the cameras' events (`plugins`, [plugins.md](plugins.md)): on or off, its own settings and state, a QR code where it has one. Who may come in through one is given in Account > Groups. The page is there while a plugin is installed. |
| Storage | Basic | works | Settings only: when the disk is full: overwrite the oldest recordings, or stop (event `REC disk full`); the event images' share (% of the disk). No recording directory: recording goes onto each disk, array or share set to Record in Disk Manager, into its own directory there (`rec`, [below](#recording-where)). |
| | Schedule | works | Per channel (or All), a Record week and a Snapshot week (two tabs), each day a row per kind of event in half hours: Continuous, Motion, Alarm, AI, POS (no POS source yet). An event row records (takes pictures) while that event goes on: from `record.pre_s` before to `record.post_s` after ([recording.md](recording.md#pre-and-post)); the Snapshot week's continuous half hours take a picture every `snapshot.interval` s, its event rows `snapshot.event_count` pictures. Also for a channel whose camera is not added yet. |
| | Record Mode | works | Per channel (or All): main stream and sub stream Auto (by the Record week), Manual (always), Stop (never); snapshots On (by the Snapshot week) or Off (`cameras[].record_main`, `record_sub`, `snapshots`), also for a channel whose camera is not added yet. |
| | Disk Manager | works | One list: a row per disk (its one partition on it; partitions of their own where a disk has several), the arrays, the shares, a disk recorded onto that is not connected; each with capacity (on one recorded onto a link to its size limit, `record_targets[].size_gb`, shown under it when set: the most its recordings take there, for a share or a disk that holds other things too; lowered, the video past it is deleted), use, mode (Record / Read only / Not used: `record_targets`, [recording.md](recording.md#several-targets)), group, state, SMART verdict (a link to the disk's SMART in Disk Maintenance), and under a row holding recordings its oldest and newest video; format (ext4 by default where `mkfs.ext4` exists, else exFAT; FAT32), mount, unmount. |
| | RAID | works (emulation; no board yet) | Arrays of whole disks through Linux md and mdadm: RAID 1, 0, 10, 5 where the kernel has them; made, formatted and mounted in one go, their state (clean, resyncing, degraded, rebuilding with its progress, failed) and members, a failed disk replaced and rebuilt onto, deleted; the `raid_degraded` alarm. An array is one disk to everything else ([below](#raid)). |
| | Disk Groups | works | The groups (add, rename, delete), each disk and share in one, and per channel the group of its main stream, its sub-stream and its snapshots; a group of redundant disks keeps a copy. |
| | Disk Maintenance | works | SMART of a SATA disk or a USB enclosure that passes ATA commands (verdict, identity, attributes with the important ones highlighted, self-tests and their log); a surface scan (Read, Verify, Write) with a sector map. |
| | Disk Quota | works | Quotas added like groups, each with its channels (a channel in one at most): the most space (GB) their main streams' recordings take together and the most days any is kept, the same for their sub-streams. Whether a channel's sub-stream is recorded is the Schedule's; the sub-streams' share of a full pool (`record.sub_share`) is the file's and the API's only. |
| | Network Storage | works | Up to 8 shares, SMB (CIFS, SMB2/3; SMB1 only where the kernel has nothing else, guest or a user) and NFS 3 or 4 (4.2, else 4.1, else 4.0), each mounted at `/mnt/nas/<name>`; Test mounts, writes and reads a file. FTP servers, not mounted: snapshots and recordings uploaded to them, by channel and kind of event (video and snapshots apart); Test logs in, writes and deletes a file. |
| System | General | works | Device name (host name), language (English for now), date and time, time zone with DST, NTP, date and time format. |
| Events | Live alarms, Camera events, Recorder events, System alarms, Actions | works | The alarm rules ([api.md](api.md#alarms), [ui.md](ui.md#events)): per camera and event, its switch, schedule and actions. The system's own alarms come from here ([below](#the-systems-alarms)). |
| Operation | Export, Import, Factory reset | works | Export the configuration to a disk (or the browser, through the API), import one, reset vigil's settings or the whole firmware ([below](#configuration-export-import-factory-reset)). |
| Account | Users, Groups | works | vigild's own users in groups with permissions, enforced by the API ([api.md](api.md#accounts-and-permissions)). The on-screen UI does not ask for a login yet. |
| Operation | Mode | works | The recorder's channel mode ([api.md](api.md#mode)). A DVR's table: a row a mode, a column a kind of input. An NVR's: the largest camera picture decoded (2MP to 12MP), the local display (Live view, Menus only, None) and a row per channel count, worked out from the board's measured video memory ([detection.md](detection.md#what-fits-the-modes-trade)). On Novatek, the analytics that fit beside each row. On SigmaStar (no analytics engine, said once), the memory the decoders take and why a row does not fit (the media heap, or `mi_vdec`'s channels). Applying reboots. |
| Operation | Maintenance | works | A reboot by the clock (daily, or weekly on a day, at a local time), held while the recorder is busy; the board's hardware watchdog, fed while vigild's threads turn ([below](#maintenance-scheduled-reboot-and-watchdog)). |
| Operation | Upgrade | works | The firmware, by OpenIPC's `sysupgrade`: from OpenIPC's build index (a channel or a build), a release archive on a USB stick or disk, or an upload through the API; checked and named before anything is written, settings kept or reset ([below](#firmware-upgrade)). U-Boot is never written. |

## Where things are kept

Settings that are vigild's own live in `/etc/vigil.yaml` like every other
setting ([api.md](api.md#the-configuration-file)): `record.on_full`,
`snapshot`, `schedule`, `quota`, `nas`, `network.vnic`, `ip_aliases`, `ddns`, `upnp`, `smtp`, `alarm`, `lldp`, `time.ntp`,
`time.ntp_interval`, `ui.language`, `ui.date_format`, `ui.time_format`.
Users and groups are in `/etc/vigil.users.yaml` (mode 0600). Passwords in
either file are sealed with the key in `/etc/vigil.key` ([security.md](security.md)). What belongs to
the system is written where the firmware keeps it:

| What | File | Written as |
|---|---|---|
| An interface | `/etc/network/interfaces.d/<if>` | a busybox ifupdown stanza (below) |
| DNS of a static address | the stanza's `pre-up` | `echo -e "nameserver A\nnameserver B" >/tmp/resolv.conf`, as on the OpenIPC wiki; `/etc/resolv.conf` links to `/tmp/resolv.conf` |
| Wi-Fi network | U-Boot environment | `fw_setenv wlanssid` / `wlanpass`; the wlan0 stanza turns them into a wpa_supplicant configuration (`wlan_conf`) |
| Wi-Fi adapter, modem | U-Boot environment | `fw_setenv wlandev <profile>`: `S40network` runs `/etc/wireless/usb` or `/etc/wireless/modem` with it at boot, which loads the driver |
| The memory split of a Mode | U-Boot environment | `fw_setenv osmem <N>M` (read with `totalmem`): Linux boots with `mem=${osmem}` and `load_hisilicon` gives the rest of `totalmem` to the MMZ; set by Operation > Mode where the platform splits its memory so, then a reboot (`mgmt_mode.c`, [api.md](api.md#mode)) |
| The split set at start | U-Boot environment | `fw_setenv osmem <N>M` and the marker `fw_setenv vigil_split <linux>M/<total>M` (`totalmem` too where there is none): before the platform starts, where the split in force (the kernel's `mem=`) is not the mode in force's within the budget's rounding, or, on a platform not split per mode (the Novatek DVRs, Xiongmai), Linux has less than vigild runs in (a fresh board's `osmem=32M`), set and rebooted for at once (`mode.auto_split`, default on; Novatek's osmem kept in hex; [architecture.md](architecture.md#mode-and-capabilities)) |
| Time zone | `/etc/TZ`, `/etc/timezone` | a POSIX TZ string (`CET-1CEST,M3.5.0,M10.5.0/3`) and the zone's name; `/etc/profile`, `rcS` and `S95vigil` export `TZ` from `/etc/TZ` |
| NTP servers | `/etc/ntp.conf` | `server HOST iburst`, read by the firmware's ntpd (`S49ntpd`) |
| Clock | the kernel, the RTC | `settimeofday`; `hwclock -w -u` when `/dev/rtc0` is there; `fake-hwclock save` |
| Host name | `/etc/hostname`, `/etc/hosts` | the name, the `127.0.1.1` line; `/etc/hostname.auto` so `S31hostname` keeps it |
| Disks | `/mnt/<dev>` | mounted where the firmware's automount (`/lib/mdev/automount.sh`) mounts them |
| Network storage | `/mnt/nas/<name>` | each share of `nas[]`, mounted by vigild |
| A firmware upgrade under way | `/tmp/vigil-fwup/` (RAM) | an upload or a download (`upload.tgz`, `download.tgz`), sysupgrade's output (`sysupgrade.log`) and what was started (`state`) |
| The upgrade expected | `/etc/vigil.upgrade` (the overlay) | the builds from and to, read back after the reboot and removed; sysupgrade keeps its own record in `/etc/sysupgrade.history` |

Every file is replaced atomically (a new file, `fsync`, `rename`). Before an
interface is changed, its old stanza is kept so the change can be undone.

### An interface's stanza

OpenIPC brings eth0 up at boot with `ifup eth0` (`S40network`) from

```
iface eth0 inet dhcp
    hwaddress ether $(get_mac eth0)
```

vigild rewrites only the method and the lines it manages (`address`,
`netmask`, `gateway`, the DNS `pre-up`, `pre-up ip link set dev eth0 mtu N`)
and keeps every other line: `hwaddress`, `metric`, the Wi-Fi `pre-up`s,
comments, other stanzas. Then `ifdown -f eth0; ifup eth0`. A static one:

```
iface eth0 inet static
    address 192.168.1.10
    netmask 255.255.255.0
    gateway 192.168.1.1
    pre-up echo -e "nameserver 1.1.1.1\nnameserver 8.8.8.8" >/tmp/resolv.conf
    hwaddress ether $(get_mac eth0)
```

**Undo.** On the screen a change is made at once and nothing is asked.
Over the network it can cut off whoever made it, so the web asks before a
port's change: *Apply* has it undone after 120 s unless the recorder is
reached at its new address, *Apply without checking* keeps it whatever
happens (the API's `confirm`, true unless given).
Reached means a web page or an API call by someone logged in, or the link
the web's Ethernet page gives (`http://<new address>/?net=<token>`, a
token of that change only: it keeps the change and gives no access),
coming in on the interface's address as it is now, not on an alias, on
Wi-Fi or on loopback. `POST /api/v1/network/ethernet/confirm` keeps it too.
Undoing puts the last kept file back and restarts the interface. Without
the undo the change stays whatever happens. If `ifup` fails outright, the
old file is back at once.

**Speed.** `link-speed N` (Mbit/s) in the stanza: vigild offers the other
end only that speed (auto-negotiation stays on, so the duplex still
agrees), through the driver's ethtool interface; without the line, all the
port has. Only the speeds the port has are listed: many recorder boards
have a 10/100 PHY and no gigabit. ifup does not know the word and passes
over it, so at boot the link comes up as the driver likes and vigild sets
the speed as it starts. A change of the speed alone leaves the address up.

### VLANs

A tagged VLAN of a wired port (802.1Q) is an interface of its own,
`eth0.<number>`, with its stanza in `/etc/network/interfaces.d/eth0.10`:

```
iface eth0.10 inet static
    hw-mac-address 00:12:31:a5:7c:02
    metric 110
    address 10.0.10.2
    netmask 255.255.255.0
```

The firmware's `if-pre-up.d/vlan` makes the interface from its name; it
fails for one without a MAC address, so the port's own is written there.
The firmware's `S40network` brings eth0 up only, so vigild brings the
VLANs up as it starts, and again whenever their port was restarted. A
gateway is usually left empty; one given has a higher metric than eth0's,
which stays the way out. A VLAN's change is never undone by itself: its
port still answers. A VLAN in the subnet of another interface is refused.
Removing one takes its aliases along. The kernel needs
`CONFIG_VLAN_8021Q` (built in or as the `8021q` module); without it the
pages say so and VLANs cannot be added.

### A second port

Boards with two wired ports have `eth1` in the list too (one a modem's
driver made is LTE's). Its stanza has a `metric`, 5100 for eth1, so that
its gateway comes after eth0's; the line also says that vigild set the
port, and those vigild brings up as it starts. A port whose stanza is
still the firmware's is shown and left alone.

### IP aliases and VNIC

More IPv4 addresses for an interface (`ip_aliases` in vigil.yaml, rows under
their interface on the Ethernet page, `/api/v1/network/aliases`) are vigild's own, not
the stanza's: the interface's address stays what the stanza says, static
or DHCP, and vigild adds the aliases beside it with busybox `ip`:

```
ip addr add 192.168.1.250/24 brd + dev eth0 label eth0:vg
```

The label marks them: vigild removes only addresses labelled
`<interface>:vg` (`ip addr del`, after setting the interface's
`promote_secondaries`, so that removing the first address of a subnet
does not take the others along), never the interface's own address or
one a script of the user's added. An interface loses its aliases when it
is taken down (a network change, `ifdown`) and when the DHCP client
deconfigures it; vigild looks at `ip -4 addr show` every 10 s, after a
network change and when the settings change, and puts back what is
missing. An alias that is an interface's own or static address, or one
listed twice, is refused when it is saved.

**VNIC** (`network.vnic`, off by default). The classic recorder's
"virtual NIC": cameras ship at a fixed private address (XM's
192.168.1.10) that the recorder's own subnet does not reach. With VNIC on,
an enabled camera at an address in 10/8, 172.16/12, 192.168/16 or 100.64/10
that none of the recorder's addresses covers (VNIC's own aside) and no route
but the default one reaches (a VPN's, a router's) gets an alias in its
/24 on `eth0`, however it was added (the Channels page, the API, a search's
auto-add). The address is the first from .250 down that is not a
camera's and that no device answers for: each is asked with
`arping -D` (duplicate address detection, sent from 0.0.0.0, so it needs
no address in that subnet), eight at most. Without `arping` none is taken.
It is written to `ip_aliases` with `auto: true` (the pages show it as
"VNIC") and removed when no enabled camera is left in its subnet, when an
address of the recorder's own comes to cover that subnet, or when VNIC is
turned off. VNIC waits 30 s after vigild starts, so that a DHCP lease that
covers the camera comes first; a subnet where every address asked answers
is tried again after 5 minutes.

## Disks

The Disk Manager lists `/sys/block` (not loop, RAM, zram or flash devices)
with each disk's partitions: model, size, filesystem (from `/proc/mounts`,
or read from the superblock), mount point, free space and a state:
`recording` (a recording pool is on it), `mounted`, `read-only`,
`not mounted`, `unformatted`, `no medium`, `system`.

A device that holds the system (it backs `/`, `/rom` or `/overlay`, is the
kernel's `root=`, or is mounted somewhere other than under `/mnt`) is never
formatted or unmounted, nor is a disk with such a partition.

**Format** names the disk and what is lost and asks with a red button (the
API's `confirm` must still be the disk's name; the screen and the web page
fill it). Recording onto the disk is
held first (the recording pool there closes its chunks and files, and
opens again when the job ends), its partitions are unmounted, and then:

- a whole disk gets a new MBR with one partition from sector 2048 (type
  0x07 for exFAT, 0x0c for FAT32, 0x83 for ext4); over 2 TiB, where an MBR
  cannot reach, the filesystem goes on the whole disk, which the firmware's
  automount also mounts;
- the start of the partition is zeroed before `mkfs`, so the firmware's
  automount, which reacts to the new partition, finds nothing to mount;
- `mkfs.ext4 -F -i 131072 -L vigil` (e2fsprogs; the default where it
  is there: a journal, so a power cut costs the unflushed tail, not the
  filesystem; an inode per 128 KiB, for the pool's few large files and
  the event pictures' small ones),
  `mkfs.exfat -L VIGIL` (exfatprogs; the default otherwise, readable by any
  computer) or `mkfs.vfat -F 32` (busybox). e2fsprogs 1.47 turns on
  `orphan_file` and `metadata_csum_seed`; the ssr621q's 4.9 kernel mounted
  such a filesystem in QEMU;
- the result is mounted at `/mnt/<partition>`.

**Unmount** holds recording off the disk and unmounts it; recording then
waits for a disk as it does when one is pulled. **Mount** mounts at
`/mnt/<dev>`, loading the filesystem's module when the kernel asks for it.

**Which disk is which.** Each filesystem's UUID and label are read from
its superblock (ext4, XFS: the UUID; FAT, exFAT: the volume serial,
`89AB-CDEF`; NTFS: its serial), as `blkid` shows them, with no tool. A
recording target names its disk by them (`record_targets[].disk`:
`uuid:`, `label:`), so it is found at whatever `/mnt/<dev>` the automount
gave it this time (`sys_disk_find`): the devices are named in the order
the kernel finds them, and a USB stick found before the SATA disk makes
the disk `sdb`. A disk that is there but not mounted is "not mounted"
(the automount mounts a disk plugged in; Mount here does it by hand).

**The recording targets** ([recording.md](recording.md#several-targets))
are listed under the disks: each with its role (record, redundant,
read-only), group, state (recording, ready, offline, waiting for disk,
read-only, error), its disk's last SMART verdict, its pool's use and the
span of its video (oldest to newest); the mounted disks and the share not
used yet are offered. A disk's model is the kernel's vendor and model
fields without the `ATA` that libata puts in every SATA disk's vendor
field (`WDC WD40PURZ`, not `ATA WDC WD40PURZ`), the same in Disk
Maintenance, RAID and the API.
Record adds one (or makes a read-only one recorded onto again), Read only
makes it playback only, Remove takes it out of recording (its recordings
stay on the disk). These edit the configuration (`record_targets`), so
they work where vigild does not manage the system too.

### Recording: where

There is no recording directory to set. Each disk, array or share set to
Record holds its own pool in a directory on it: `record_targets[].dir`,
`rec` by default, under wherever the disk is mounted (`/mnt/sda1/rec`), or
a share's `/mnt/nas/<name>/rec`. A fresh install records as soon as one
disk is set to Record in Disk Manager. The recorder records only onto
disks (SATA, USB block devices) and network shares, never onto its own
flash or RAM.

Two keys remain in the file, neither shown on the screen or the web page:
`record.path`, an older file's one pool (used while `record_targets` is
empty; the Disk Manager turns it into the target `main` on its disk the
first time a disk's mode is changed), and `record.allow_rootfs`, for the
host tests only, which record into the build tree.

## RAID

Storage > **RAID** and `/api/v1/storage/raid` ([api.md](api.md#management))
make arrays of the recorder's disks the way recorders with several bays
do, with the kernel's md driver doing the RAID and mdadm writing the
superblocks (`src/sys/sys_raid.c`): vigild does no RAID of its own. An
array is one block device, `/dev/md0`, which the Disk Manager lists,
formats, mounts and records onto like any disk; a recording target names
it by its filesystem's UUID like any disk.

| Level | Disks | Room | Survives |
|---|---|---|---|
| RAID 1 (mirror) | 2 or more | one disk | all but one failing |
| RAID 0 (stripe) | 2 or more | all of them | none: one failing loses everything |
| RAID 10 | 4, 6, 8 | half | one disk of each mirrored pair |
| RAID 5 | 3 or more | all but one | one |

Only the levels whose module (or built-in personality) the kernel has are
offered. RAID 6 is not: it gives two disks to parity, and these boards
have one SATA port (more disks are USB disks, or a port multiplier's).

**Making one.** Whole disks only (not a partition, not the system's
disk, not a member of another array, at least 1 GiB); their names are
given again to confirm, since everything on them is erased. As a job:
recording held off their mounts and the mounts unmounted; each disk's
old md superblock erased, its first 2 MiB zeroed and its partitions
dropped (no old partition table or filesystem for automount.sh to mount);
the md modules loaded (`modprobe md_mod raid1 ...`, where they are
modules); `mdadm --create /dev/mdN --run --metadata=1.2 --level=L
--raid-devices=N --bitmap=internal`, the bitmap but for RAID 0 (a power
cut, common on a recorder, then costs a resync of what was being
written, not of the whole disks); `/etc/mdadm.conf` rewritten from
`mdadm --detail --scan` (`HOMEHOST <ignore>`: an array keeps its number
when the host name changes); the array formatted whole (ext4 by default;
no partition table: md0 has one minor) and mounted at `/mnt/mdN`. A new
mirror resyncs at once ("resyncing", with its progress); it is usable
meanwhile, and md gives recording's writes the disks first. Metadata 1.2
puts the superblock 4 KiB in and the data after it, so a mirror's member
holds no filesystem at its start and is never mounted on its own.

**State.** Read from sysfs (`/sys/block/mdN/md`: `level`, `raid_disks`,
`array_state`, `sync_action`, `sync_completed`, `sync_speed`, and each
member's `dev-<name>/state` and `slot`), never from mdadm's text:

| State | When |
|---|---|
| clean | every slot holds an in-sync member |
| resyncing | the members made the same (after creation, after an unclean stop) |
| rebuilding | a member being rebuilt (md's `recover`), with its progress and time left |
| checking | a check or repair asked for |
| degraded | a slot empty or its member failed, no rebuild under way |
| failed | more members gone than the level can do without (RAID 10: both of a pair) |
| inactive | assembled but not running |

The members are listed by slot (an empty slot as "missing"), then spares
and failed members. The Disk Manager shows an array as a disk ("RAID 1,
2 disks") and each member as "raid member" with its array; a member is
never formatted or mounted, and a disk carrying a member's superblock of
no running array (another recorder's, an old one) may be formatted, which
erases it.

**A disk failing.** md marks the member faulty and the array runs on
degraded; recording does not notice. The management timer looks at the
arrays every 5 s: each change of state is an event ("RAID md0: degraded
(sdc failed)", "RAID md0: rebuilding", "RAID md0: clean"), mailed with
the other troubles when mail is set; a member failing or missing is an
alarm log entry (`raid_degraded`, or `raid_failed` when the array is
lost); and while any array is degraded, rebuilding, failed or not running
the `raid_degraded` alarm is on, which the alarm rules turn into a
buzzer, a popup, a mail, the alarm center (System alarms on the Events
screen). An array that failed takes its recording target offline as an
unplugged disk does (`no_disk`, `disk_error`). The first sync of an array
made here is no alarm: md makes a RAID 5 degraded and rebuilds its last
disk ("first sync" in the events, `initial` in the API), and a mirror
resyncs; only a member failing meanwhile is.

**Replacing it.** Replace names the new disk (and, optionally, the member
it replaces: a member that is still good but whose SMART says failing is
taken out first, refused when the array cannot do without it). As a job:
the new disk cleaned as for a new array, the failed and detached members
taken out (`mdadm --remove failed`, `detached`), `mdadm --add`; md
rebuilds onto it while recording goes on. A disk added to an array with
nothing missing is a spare, which md uses as soon as a member fails.
Remove takes a member out (failed first); Delete stops the array (its
mount unmounted first, asked first with a red button; the API's
`confirm` is the array's name) and erases the
members' superblocks.

**Assembly.** vigild assembles the arrays itself rather than an init
script: the SATA module and USB disks come up late at boot. Every 30 s
the timer looks for disks carrying a member's superblock that are in no
running array; when there are some (and not the same ones it tried in
the last 5 minutes) it runs `mdadm --assemble --scan --run` as a job:
`--run` starts an array missing a member degraded, so a disk that died
while the recorder was off does not stop recording. An array that comes
up running with a filesystem is mounted at `/mnt/mdN`, as automount.sh
mounts a disk plugged in (it has no rule for md devices); its recording
target, named by its UUID, finds it there.

### RAID and disk groups

Both keep video when a disk dies, at different levels, and the pages
offer each for what it does best:

| | RAID (md) | A redundant disk group |
|---|---|---|
| What is copied | every block of the array: all cameras, the index, the logs | the chosen cameras' video |
| Where | disks of this recorder, the same size | any other target: another disk, of any size, or a network share |
| A disk dies | nothing is lost, recording does not stop; a new disk is rebuilt onto | the other copy plays; the dead target's cameras record on in the copy's group |
| Costs | the redundant levels give half (RAID 1, 10) or one disk (RAID 5) of the room; a rebuild loads the disks for hours | the room of the copy, and the writes twice for those cameras only |
| Protects from | a disk failing | a disk failing, the recorder's disks stolen or burnt (a copy on a share), a filesystem lost |

So: an array is the answer to "a disk must not stop recording or lose
video", for every camera, inside the recorder; a redundant group is the
answer to "these cameras' video must also be somewhere else". They
combine: an array as the record target and a share as the redundant
copy of the important cameras. So the pages keep one way each and never
two mirrors of the same thing: the RAID page makes arrays and says, under
them, that an array is recorded onto from the Disk Manager and that a
copy of chosen cameras elsewhere is Disk Groups' redundant group; the
Disk Manager and Disk Groups show an array as one disk, and its members
not at all as places to record (a member is neither formatted nor
mounted), so a redundant group cannot be put on an array's own disks.

**Measured** only in emulation, never on a board. The `ssr621q` machine
of [qemu-bench](https://github.com/OpenIPC/qemu-bench), OpenIPC's QEMU
models (OpenIPC `ssr621q_lite` image with the RAID option, the vigil of this
change; a 4 GiB disk on the AHCI port and a 4 GiB `usb-storage` disk; one
fake NETIP camera): a mirror of the two made through the API (made,
formatted and mounted at `/mnt/md0` in 6 s, resynced at 12-48 MB/s),
recorded onto as a target named by its UUID; the USB disk pulled (the
monitor's `device_del`): md marked it faulty, the page's state "degraded"
with "sda failed", the `raid_degraded` alarm and its log entry, recording
went on without a dropped frame; a new USB disk plugged in (`device_add`)
and put in its place: rebuilt (`recover`, about 1.5 min), the alarm
ended; one recording span covered it all. QEMU reset (a power cut):
vigild assembled md0 from its members (now named differently), mounted
it, and recording resumed. On `hi3536dv100` (the same with three disks:
the AHCI's and two USB): a RAID 5 made, recorded onto, a USB member
pulled, a fourth disk put in its place, reset in the middle of the
rebuild: assembled degraded, the rebuild went on from where it was,
mounted, recording resumed. In emulation a third disk at once on
`ssr621q` (its AHCI drive and two `usb-storage`) aborts QEMU, so RAID 5
and 10 were not tried there; the `hi3536dv100` machine attaches no
`if=ide` drive to its AHCI (`-device ide-hd,bus=ide.0` does). How md's
resync shares a real disk with recording, a SATA port multiplier, a
real disk dying (rather than vanishing), and the boards' RAM with
raid456 loaded are unverified.

## Network storage

`nas:` in `vigil.yaml` is a list of up to 8 shares (Storage > Network
Storage, [ui.md](ui.md#storage); `/api/v1/storage/nas`,
[api.md](api.md#management)). Each is mounted with mount(2) (busybox has
no NFS helper; a password never shows on a command line) at
`/mnt/nas/<name>`, by the management timer, and tried again every 60 s
while it is not mounted. A share whose settings change is unmounted, with
recording and the logs held off it as off a disk, and mounted again; a
removed one is unmounted and its mount point removed; the others are left
alone. Each has its own state: what mounted (`SMB 2.1`, `NFS 4.1`) or why
not.

- **SMB**: `//server/share`, `vers=2.1` unless the options say otherwise,
  SMB1 only where the kernel has nothing newer. *Guest* logs in as the
  guest (user `guest`, empty password: the 4.9 kernel's client ignores
  `guest`); otherwise the user and the password.
- **NFS 3**: `vers=3,nolock` (no statd on the board).
- **NFS 4**: `vers=4.2`, else `4.1`, else `4.0`: the next is tried when
  the kernel (built without that minor version) or the server refuses
  one; a server that does not answer is not asked three times. A `vers=`
  in the options is taken as it is.

What the kernel can mount is looked up in `/proc/filesystems` and the
module tree (`cifs.ko`, `nfsv3.ko`, `nfsv4.ko`); a type it cannot mount is
said in one line, naming the kernel option. A share set to
Record in Disk Manager records into `/mnt/nas/<name>/rec` (its
`record_targets[].path`), taking all the share's free room but a reserve
unless its size limit says less (a click on its capacity in Disk Manager,
`record_targets[].size_gb`; a server-side quota the share's filesystem
does not report, a per-user quota, is not seen). An older `vigil.yaml` with one `nas:` object
(mounted at `/mnt/nas` itself) is read as the share `nas`, its recording
paths moved from `/mnt/nas/...` to `/mnt/nas/nas/...`, logged and written
back in the list's form; a share still mounted at `/mnt/nas` itself is
unmounted first.

- **FTP**: not mounted (the boards have no FTP filesystem and no FUSE):
  an upload destination. vigild's own client (`src/core/ftp.c`: passive
  mode, binary, the folders made as needed) sends saved snapshots and
  recordings to the server's `path`: the channels and kinds of event its
  `video_cameras`/`video_events` and `snapshot_cameras`/`snapshot_events`
  choose ([recording.md](recording.md#uploads-to-ftp)). *Anonymous* logs in as
  `anonymous`; otherwise the user and the password (sealed in the file
  like the others). Its state is its uploads': how many went up, or why
  the last session failed. Test logs in, makes the path, writes a small
  file there and deletes it. It is never a disk to record onto, and never
  a backup destination.

## Video backup

Recordings copied off the recorder (the BACKUP page, [ui.md](ui.md#video-backup);
`/api/v1/backup/…`, [api.md](api.md#video-backup)) are **jobs in vigild**
(`src/core/bak_jobs.c`, the destinations in `src/sys/mgmt_backup.c`), not
in the page or the API request: one worker, at most 8 queued or running,
the last 16 remembered.

**Destinations.** Every mounted disk or partition the Disk Manager lists
(not a system device), and each network share mounted at
`/mnt/nas/<name>` (`nas:<name>`, labelled by its name); the files go into
`vigil-backup/` there. A read-only mount is
listed, not usable. A disk or share that recording uses (a recording
target of any role, Record, Redundant or Read only in Disk Manager, or
the one holding `record.path`) is never offered, and named through the
API it is refused: a backup there would take the room of the video it
copies. Free room, as shown and as a job counts it, leaves out the room
kept for the logs and the snapshots ([recording.md](recording.md)): a
backup never takes that. The API may also name a
directory by its path, judged as a recording directory is (on a disk, not
flash, RAM or read-only; the root filesystem only with
`record.allow_rootfs`). On vfat a file stays under 4 GiB (4 GiB less
64 MiB, for the moov of a classic MP4); a smaller size can be asked for.

**A job** looks the recordings up first (the segments in each range,
`record.block`: [recording.md](recording.md#segments), or the windows
around the events asked for), plans the files (each segment a file of its
own; within one, a file per run of windows with no other recorded video
between them, or one per window), refuses
to start when the estimate does not fit in the free room, then writes
them one after the other: `<name>.part`, synced and renamed when complete.
A file is cut at a fragment where the size limit or a change of the
stream's format falls, the next one starting with the fragment that
starts there, so no frame is lost or written twice. A chunk that the ring
reused while a job waited fails its file (said, the others go on); a
destination that fills up or fails ends the job and removes the file
under way. Cancel stops at the next write, the same.

**Recording first.** The worker runs at the lowest best-effort I/O
priority and at nice 10; it writes at most 12 MiB/s; it waits while the
recording writer's queue is over half full (the disk cannot keep up with
both: "waiting: recording is busy"); and every 8 MiB written is synced and
dropped from the page cache, so a 4 GiB backup does not push the
recorder's own buffers out of 84 MB of RAM.

**Safe to remove.** A job that asked for it unmounts its disk when it ends
well (and no other backup goes there): "sdb unmounted: safe to remove",
also an event; the Jobs page offers Unmount afterwards. A disk is neither
unmounted nor formatted while a backup writes to it, and vigild's stop
cancels a backup under way (waiting 2 s for a write to a stick that went
away).

## Disk maintenance

**SMART** is read by vigild itself: the firmware has no room for
smartmontools, and five ATA commands are all it takes. They go to the
drive as ATA PASS-THROUGH (SAT: the 16-byte command, the 12-byte one
where a USB bridge knows only that) through the `SG_IO` ioctl on
`/dev/sdX`: libata translates for a SATA disk, a USB enclosure's bridge
in its firmware. IDENTIFY DEVICE gives the model, serial, firmware,
capacity, sector sizes, rotation rate (or solid state) and the SATA link
speeds; SMART READ DATA and READ THRESHOLDS the attribute table and the
self-test state; SMART RETURN STATUS the drive's own verdict; READ LOG
06h the self-test log. A USB stick, a memory card or a bridge without SAT
answers none of it: "SMART not available", and why. NVMe is not handled
(the recorders have none).

The verdict:

| | When |
|---|---|
| Failing | the drive says so (RETURN STATUS), an attribute is at or below its threshold (not an error rate, below), or the last self-test failed |
| Warning | a raw count that only grows on a sick disk is not zero: reallocated sectors (5), reallocation events (196), pending sectors (197), offline uncorrectable (198), reported uncorrectable (187), command timeouts (188), spin retries (10), end-to-end errors (184); interface CRC errors (199), which are usually the cable or the connection, not the disk; an attribute that was at its threshold once (worst); hotter than 55 °C (an SSD: 70 °C); an SSD with 10 % of its life left or less |
| Good | none of that |
| Unknown | no SMART, or SMART off |

The error rates (raw read 1, seek 7, soft read 13, ECC recovered 195) count
for none of it: they are scores of the drive's own making that swing with
use, and on a good Seagate may stand at the threshold. They are shown; a
drive that takes one for a failure says so itself.

Raw values are decoded where their meaning is common: temperatures with
the minimum and maximum some drives keep, power-on hours (the low 32
bits), spin-up time in ms, Seagate's three command-timeout counters.
Self-tests (short, extended) run inside the drive, which keeps working.

**The surface scan**, like Victoria or MHDD, reads a range of LBAs block
by block on a thread of vigild and times each block:

| Mode | How |
|---|---|
| Read | `pread` with `O_DIRECT`: no page cache, the disk's own time |
| Verify | ATA READ VERIFY SECTORS EXT through the same pass-through: the drive reads the block into nothing, no data crosses the cable. Where nothing passes it (a USB stick, some bridges), the scan reads and says so |
| Write | destructive, as Victoria's Write: each sector gets a pattern (its LBA, the scan's nonce, a fixed byte), each block's write timed, and the map and the classes are the writes'. With *read back and compare* (on by default: a block that takes a write but does not keep it is found only so; `compare` in the API) a second pass reads every block back: one that does not come back as written is an error on its cell, its read time not counted. The disk is opened `O_EXCL`, which the kernel refuses while a partition of it is mounted; afterwards the kernel re-reads the (now gone) partition table, and the disk has no filesystem: the result says so and the screen offers Format (Disk Manager); nothing re-adds it by itself |

Each block falls in a class by its time: under 5, 20, 50, 150, 500 ms,
500 ms or more, or an error (a failed read, a drive error, a block that
reads back different); the classes are counted and the errors' LBA
ranges listed. The map is up to 2000 cells over the range, each the worst
class of its blocks. The default block is 256 sectors (128 KiB);
Victoria's thresholds assume that size.

Rules: one scan at a time; whole disks only. **Write** on any disk but
the system's and a RAID member's: one in a running array (take it out of
the array first), or one carrying the superblock of an array that is not
running (one that did not assemble, a member missing: format it first if
that array is no longer wanted), confirmed: the screen names its model,
serial and size, says that everything on it is lost, that recording onto it stops (naming the
cameras that carry on onto their group's other disks and those that stop
recording, their group having no other) and that it is unmounted, and
asks with a red button; the API's `confirm` is the disk's name. Then, as
a job: recording onto it is suspended (`rec_store_suspend`: its pools
close, its groups' other disks take their cameras), its partitions are
unmounted, the write starts. **Read and Verify** of a disk recorded
onto: Start asks whether recording onto it pauses for the scan (the
times are then the surface's alone; the same suspension, as a job; the
status says "recording paused") or goes on beside it (the scan's thread
at the idle I/O priority so recording goes first: the CFQ scheduler
honours it, Verify's ATA commands bypass the scheduler; the times
include recording's). A disk not recorded onto is not asked about.
**The suspension always ends**: when the scan ends, however it ends
(done, stopped, failed), when it cannot start after all, and, should
neither happen, by the management timer within a second of no scan
running; it lives in memory only, so a restart of vigild ends it too. A
format of the scanned disk waits for the scan, and so does a mount during
Write. The scan goes on when the page is left; stopping
vigild stops it after the block under way (Write leaves the disk partly
written). Events: `disk sdb: surface scan (read) started`, `... done, 0
bad ranges`. Errors are counted per block read or written, so Write's
read-back can count a block its write already failed; the bad ranges list
each LBA range once.

## Recording policies

The cameras are recorded into a pool of chunk files used as a ring
([recording.md](recording.md)), a DVR board's own inputs too.

- `record.on_full`: `overwrite` (the default): when no chunk is free, the
  one holding the oldest video is reused, whichever camera it held.
  `stop`: nothing is reused; a stream that needs a chunk stops with the
  event `REC disk full` and the state `disk full`, until one is free
  (recordings deleted, `DELETE /api/v1/record/recordings`).
- `quota`: named limits, each shared by its channels (`cameras: "1,3"`;
  a channel is in one quota at most): the most gigabytes their main
  streams' recordings take together and the most days any of them is
  kept (`max_gb`, `max_days`), and the same for their recorded
  sub-streams (`sub_max_gb`, `sub_max_days`). A stream whose quota one
  more chunk (chunks counted at their full size) would put over its size
  takes back the oldest chunk of that kind among the quota's channels,
  whichever recorded it, instead of a free one; once a minute, a quota
  over its size (one lowered meanwhile) frees its channels' oldest chunks
  down to it, and their chunks whose video ended more than its days ago
  are freed. Channels outside the quota and the other kind of stream are
  never touched. An older file's per-camera
  entries are read as one quota per channel, named `CAMn`, with the same
  limits.
- `cameras[].record_main`, `record_sub` (Record Mode): each stream
  `auto` (by the channel's Record week, the alarm record action included),
  `manual` (all the time) or `stop` (never); the main stream `auto` and the
  sub-stream `stop` by default. A recorded sub-stream goes into chunks of
  its own. Changed without reconnecting. Set on the Record Mode page per
  channel; a channel without a camera keeps them in its empty slot of
  `cameras[]` (`protocol: ""`), and a camera added there (the Channels
  page, a search's Add, `POST /api/v1/channels/N/assign`) keeps them. An
  older file's `record_sub: on` is read as `auto`, `off` as `stop`.
- `record.sub_share` (the file and the API only): when the pool is full, the part of it the recorded
  sub-streams keep (percent); the main streams keep the rest and each
  kind reuses its own oldest chunk inside its part, so the low-resolution
  copy is kept longer ([recording.md](recording.md#sub-streams)). 0 (the
  default): the oldest chunk goes, whichever stream it holds.
- `schedule`: per channel two weeks, `kind: record` and `kind:
  snapshot`, each made of entries of one kind of event (`event`:
  `continuous`, `motion`, `alarm`, `ai`, `pos`), 7 strings of 48 letters,
  one per half hour from 00:00 local time, Monday first: the row's letter
  (`C`, `M`, `A`, `I`, `P`) on, `-` off. A channel's entries of one week
  add up; a channel without Record entries records all the time, without
  Snapshot entries it takes no pictures by the schedule. A half hour
  records when its continuous row is on, or an event row is on and that
  event goes on: `motion` the camera's motion; `ai` a person, a face, a
  vehicle, an animal, a line crossed, a field entered; `alarm` its alarm
  input or another alarm it raises, or an alarm rule's record action;
  `pos` a sale at a POS terminal, which nothing reports yet (never on).
  Not recording, the channel stops handing its stream to the pool (what
  follows is a new span) and keeps its stream; recording resumes at the
  next keyframe. In an event half hour between events, the stream goes
  to the pre-record buffer instead, and an event (or a continuous half
  hour) records it first: `record.pre_s` before the event, `record.post_s`
  after ([recording.md](recording.md#pre-and-post)). An older file's
  entry (no `event`: `C` continuous, `M` motion only, `-` off) is read as
  it was: `C` the continuous row, `M` the motion, AI and alarm rows. A
  schedule change restarts nothing.
- `record.chunk_mb`, `pool_mb`, `fragment_s`, `flush_s`, `index_save_s`,
  `pre_s`, `post_s`: the pool's ([api.md](api.md#the-configuration-file)). A pool keeps the
  chunk size it was made with.
- `record.segment` and `record.keep` are no longer used (the local
  inputs go into the pool too); they stay in the file and the API, so
  existing files, `-S`, `-K` and clients keep working, and the UI no
  longer shows them.

## Snapshots

Still pictures ([api.md](api.md#snapshots)) are kept in one directory of
JPEG files on the recording disk: `snapshot.path`, else next to the
recordings (`/mnt/sda1/rec`: `/mnt/sda1/snapshots`), or a
USB stick by giving its path. Like the recordings it is used only
on a disk: never the root filesystem (the flash; `record.allow_rootfs` is
for the host tests), never a RAM or flash filesystem, never read-only;
with no disk there a picture is refused, not written to the flash. The
files' names say the channel, the time and why (`manual`, or the camera
event: `motion`, `human`, ...). After each picture the oldest go while the
directory's snapshots take more than `snapshot.max_mb` (1 GiB by default;
nothing but snapshots' files is touched). While a disk is being unmounted
or formatted (Disk Manager), no picture is written to it. By each
channel's Snapshot week (`schedule`, `kind: snapshot`; its Record Mode's
`cameras[].snapshots` on): a continuous half hour takes a picture every
`snapshot.interval` s (named `schedule`), an event half hour
`snapshot.event_count` pictures `snapshot.event_interval` s apart as an
event of its kind starts (a licence plate: one, in the AI row's half
hours). An older file's `cameras[].snapshot_on_event: on` is read as a
Snapshot week of motion, AI and alarm events all week. An event's
pictures are mailed together through the SMTP settings
when `snapshot.mail` is on: a `multipart/mixed` message with the JPEGs as
base64 attachments, through curl like the other mails. The AI page's Event
search shows an event's picture beside it (within 30 s of its start, the
same camera and kind: [ui.md](ui.md#ai)). The weeks and the interval are
set on Storage > Schedule's Snapshot tab, whether a channel takes them on
Record Mode, the other settings on Events > Actions; all are in
`vigil.yaml` and the API's `snapshot` and `schedule` sections.

## Time

The time zone is one of a list of named zones (tzdata's strings, each one
checked against what the C library makes of it), or one of one's own: an
offset, and optionally daylight saving time with its offset and the
month, week, weekday and time it starts and ends. That becomes a POSIX
string with numeric names, `<+01>-1<+02>,M3.5.0,M10.5.0/3`. vigild uses a
new zone at once; other programs when they start again.

NTP: the servers go to `/etc/ntp.conf` and the firmware's ntpd is restarted
to read them; turning NTP off stops it, at once and whenever vigild
starts. vigild also asks the servers itself (`ntpd -n -q`) every
`time.ntp_interval` minutes and on "Sync now", which shows the last
synchronisation and sets the clock if the daemon is not running. A clock
set by hand is written to the RTC when there is one, and to fake-hwclock.

## Accounts

See [api.md](api.md#accounts-and-permissions): users in groups, each group a
set of permissions (live view, playback, PTZ, cameras, storage, network,
system, users), the built-in groups `admin` and `user`, and the system
account (root) that always logs in as an administrator, so nobody is
locked out.

## Firmware upgrade

The firmware is OpenIPC's and so is the tool that writes it:
`/usr/sbin/sysupgrade` (OpenIPC/firmware `general/overlay/usr/sbin/sysupgrade`).
vigild does what sysupgrade cannot do with a screen, before handing over:
it gets the archive, checks it, says what will change and asks, then
gets the recorder ready and runs `sysupgrade --archive=<file> [-n]`. The
Upgrade page (Operation, [ui.md](ui.md)) and the API
([api.md](api.md#firmware-upgrade)) do the same, through `mgmt.h`.

**Where the firmware comes from.**

- *OpenIPC's build index* (the manifest,
  `https://openipc.github.io/firmware/manifest.flat`, or builder's for a
  device profile; `MANIFEST_URL` in vigild's environment overrides it, as
  for sysupgrade): Check online reads it for this board's platform key
  (`<soc>_<variant>` from `BUILD_PLATFORM`, after the manifest's `@alias`
  records), the `nightly` and `latest` channels and each build, newest
  first, with its size; per build the split NOR package
  (`openipc.<soc>-nor-<variant>-split.tgz`) where one is listed. vigild
  downloads it with curl onto the recording disk (`vigil-fwup/` beside the
  recordings) when it has room for it and 16 MB more, else into
  `/tmp/vigil-fwup` (RAM), showing the bytes as they come. RAM is checked
  for what sysupgrade will hold there: the image it unpacks into `/tmp`,
  the archive too when it is in `/tmp`, and 8 MB of its own; a sysupgrade
  that takes `--vigil` stops vigild when the unpack is short of memory, so
  vigild's own resident memory counts as room. (Before, the archive always
  went to `/tmp` and vigild's memory was counted as taken: an 80 MB
  SigmaStar NVR was refused "not enough free memory" every time, while
  `S95vigil stop; sysupgrade --archive` from a shell worked.) The archive
  on the disk stays there until the next online download replaces it. The
  manifest (2 MB) is fetched there too when there is a disk: in `/tmp` it
  was RAM, and those 2 MB had the OOM killer take vigild on that NVR. A
  name that does not resolve because no DNS server is set (a static address
  without one) is said so; a stalled transfer is given up after a
  minute, a slow one finishes. The manifest and the archive are fetched
  over `https://` only (curl `--proto =https --proto-redir =https`): a
  manifest row with another address is refused, and so is a redirect to
  one. The download stops at the size the manifest gives (curl
  `--max-filesize`, and vigild watching the file), or with no size at
  24 MB within the room in `/tmp` and RAM, so a server that sends more
  cannot fill the RAM. (A manifest `MANIFEST_URL` names as a `file://`
  path may list `file://` archives: a copy on the recorder, the tests.)
- *A release archive on a mounted disk*: `*.tgz` in the directories under
  `/mnt` and one level below, named like a release archive
  (`openipc.<soc>-...`, `<soc>_<variant>_<device>-...`); one for another
  SoC is listed as such. It is read where it is, not copied.
- *An upload* through the API, streamed into `/tmp/vigil-fwup` as it
  arrives.

`/tmp` is RAM. Before an upload or a download is stored, vigild checks
that RAM holds it twice over (the archive and sysupgrade's unpack of it)
plus 8 MB for sysupgrade's RAM root and its reserve, and refuses with the
numbers otherwise. vigild's own memory is not counted: sysupgrade stops
it before it unpacks.

**The check**, before anything changes: the archive's listing (which
decompresses all of it: a cut-short upload fails here); its images for
this SoC (`firmware.bin.<soc>`, the split NOR image, or `uImage.<soc>`
and `rootfs.squashfs.<soc>`), each covered by a `.md5sum`; their
checksums; the kernel's uImage header (its name must end in this SoC; its
date); and the build in its rootfs: the squashfs is copied out to
`/tmp/vigil-fwup` (when RAM allows) and its `/etc/os-release` read out
of it (`BUILD_ID`, `GITHUB_VERSION`) without mounting it, walking the
squashfs and decompressing its blocks with `xzcat`. sysupgrade itself
mounts the image through a loop device to read the same file, and the
ssr621q's kernel has none: its own look says "not readable" there, and
its history records the new build as `unknown`. When vigild cannot read
it either, the question says the build is not known before writing and
gives the kernel's name and date. sysupgrade checks it all again.

**What that proves, and what it does not.**

- *The way here*: online, TLS to the release host (`openipc.github.io`
  for the manifest, `github.com` and its download host for the
  archives), whose certificate curl checks against the recorder's CA
  certificates: an archive cannot be changed on the way.
- *Damage*: the `.md5sum` files are members of the same archive, so the
  checksums find an archive that is cut short or corrupted, not one that
  was replaced: whoever can replace the archive can replace its
  checksums too.
- *The right firmware*: the images are for this SoC, the kernel's uImage
  name ends in it, the package is NOR's, and the manifest's row is this
  board's platform key.
- *Not checked*: who made the archive. OpenIPC's releases are not signed,
  so there is no signature to check, and sysupgrade itself checks no
  more than the archive's own checksums. GitHub lists a SHA-256 for each
  release file, but from the same host over the same TLS as the
  archive, so it would add nothing to what TLS gives. An archive from a
  disk or an upload is as good as whoever put it there (an upload needs
  the API's `system` permission).

**The question** names the build running (`/etc/os-release`) and the one
to be written, where it comes from, and the settings: kept (sysupgrade
carries the overlay over: on the split NOR layout it stages the overlay's
files after the new image for the first boot to restore) or reset (`-n`:
the overlay is erased; cameras, users, passwords, everything; the
recordings on the disks stay). The API can skip it (`"confirm": true`,
its default).

**Then**, in this order:

1. The RTSP, ONVIF and NETIP servers and a camera search are stopped
   (vigild's main loop does it), recording into `record.path` is held (the
   channels close their segments) and the disks are synced.
2. `/tmp/vigil-fwup/state` and, unless the settings are reset,
   `/etc/vigil.upgrade` say what is being written.
3. The screen shows the upgrade's screen (the steps, "do not power off"),
   and the pages get it over the WebSocket; 0.7 s later sysupgrade starts,
   in a session of its own, its output into
   `/tmp/vigil-fwup/sysupgrade.log`, which vigild reads for the stages.
4. sysupgrade takes its lock (`/tmp/sysupgrade.lock`), and as it frees
   resources for the unpack it stops vigild with `S95vigil stop` (SIGTERM),
   within a second or two. vigild draws its last frame, leaves the display
   on (`hal_keep_screen`: on SigmaStar the display device stays enabled
   and fbdev.ko's GOP keeps the frame; on HiSilicon VO keeps running under
   hifb) and exits. S95vigil's supervisor does not start it again while
   the lock is there. A sysupgrade that takes `--vigil` (its script
   handles the option; proposed for OpenIPC/firmware, as `--web` keeps
   majestic) is given it, and stops vigild only just before the flash,
   so the screen and the API follow its unpack and checks too.
5. sysupgrade unpacks, checks, prints the from and to, moves the flash
   phase into RAM (on the split NOR layout it hands PID 1 over to a RAM
   root, which ends every other process), writes `firmware.bin` and the
   settings, and reboots. While it writes it serves its log on port 80
   (`curl -sN http://NVR/`), which vigild's web server has left free.
6. After the reboot vigild finds `/etc/vigil.upgrade`: the build running
   is the one written, and the page and the API say Upgraded, from which
   build (or that the recorder came back on the old one).

A refusal before sysupgrade's first write (a checksum, a SoC, the
memory, a card that will not unmount) leaves the recorder as it was:
sysupgrade puts its services back and starts vigild again, which finds
the state and the log in `/tmp` and reports the failure in sysupgrade's
own words ("... Nothing was written."). A failure while vigild still runs
(another sysupgrade holds the lock) is reported at once, and the servers
and recording come back.

**What is refused**: a second upgrade, a sysupgrade started elsewhere (its
lock names a live process), a format, mount or unmount under way, a
surface scan (stop it first, Storage, Disk Maintenance), a network change
waiting for its confirmation. Getting and checking can be cancelled; from
the confirmation on nothing can be stopped.

**How long**: on the ssr621q's 16 MiB NOR the flash phase writes about
7.5 MB, then the board boots. In emulation (the `ssr621q` machine of
[qemu-bench](https://github.com/OpenIPC/qemu-bench), OpenIPC's QEMU
models, whose flash takes almost no time to write) vigild was stopped 3 to 4 s after the
confirmation, the upgrade's picture stayed on the screen until about 21 s,
U-Boot's logo followed, and the live view was back on the new firmware
about 34 s after the confirmation. A real NOR chip erases and programs far
slower, so the upgrade's screen says "a few minutes".

## Maintenance: scheduled reboot and watchdog

Operation → Maintenance and the web interface's System → Maintenance: the
settings, `reboot` and `watchdog` in `vigil.yaml`. What each does now (the
next reboot, what holds it, the last one; the watchdog's state and
driver) is in the API ([api.md](api.md#management)).

### Scheduled reboot

`reboot.schedule` is `off`, `daily` or `weekly` (`reboot.day`, `mon` ..
`sun`), at `reboot.time` (`HH:MM`) in the recorder's local time: the time
zone of System → General, which vigild applies to itself when it is set.
The management timer looks every second (`mgmt_reboot.c`, the clock in
`src/core/autoreboot.c`):

- **When.** Each day the schedule falls on has one instant: the first
  moment the wall clock reads `HH:MM` or later. On the night the clocks
  go forward a time they skip (02:30 in Central Europe) is the first
  minute after the jump (03:00 summer time); on the night they go back a
  time that comes twice is taken the first time.
- **How.** As the UI's Exit → Reboot: `mgmt_power_request`; vigild stops
  as on SIGTERM (every channel closes its segment, the recording store
  its chunks and index), the disks are synced, then busybox's `reboot`.
  The operation log gets `scheduled_reboot` (by the system, with the
  schedule), then `reboot`.
- **Held**, not skipped, while a firmware upgrade (vigild's or a
  `sysupgrade` from elsewhere: its lock), a format, mount or unmount, a
  surface scan, a video backup or a network change waiting for its
  confirmation is under way: it goes as soon as that ends, up to two
  hours late; after that it is skipped until the next one. Held and
  skipped are in the operation log and the event strip.
- **Once.** Never twice for one instant: the instant acted on is kept in
  `/tmp/vigil-reboot.done` (RAM: a vigild started again without a reboot
  finds it), and an instant the board has booted since is done too, so a
  board back within the same minute (or within the repeated hour in
  autumn) does not go again. A board up for less than five minutes
  is not rebooted by the clock (it just was, or its clock may still be a
  guess); a clock before 2020 (not set yet) never. An instant vigild was
  not running for is not caught up.

### Hardware watchdog

With `watchdog.enabled` (the default) vigild opens `/dev/watchdog` as it
starts, before the platform's init, sets `watchdog.timeout` (60 s; 10 to
300) with `WDIOC_SETTIMEOUT`, and feeds it from a thread of its own every
second (`src/sys/wdog.c`) -- but only while every thread it cannot do
without keeps turning (`src/core/health.h`):

| Thread | Silent for longer than this stops the feeding |
|---|---|
| the main loop (the screen; headless: the status loop) | 60 s |
| each camera session (main, sub; it also feeds the decoder) | 120 s |
| each recording target's writer | 180 s |
| start-up, until the main loop turns (the platform's init) | 180 s |

A decoder call that never returns, a disk that never answers, a deadlock,
a kernel that no longer schedules vigild: the watchdog is no longer fed,
and the board resets `timeout` seconds later. What stalled is said once
in the log, the event strip and the operation log (`watchdog`), and on
the page; a thread that turns again is fed again.

Disarmed with the magic close (`V`, then close) when vigild stops for a
reason it did not choose (SIGTERM: `S95vigil stop`, sysupgrade, the
shell), as soon as its loops end, so that what follows -- a flash -- is
not reset under it; before a shutdown or a factory reset; and when
`watchdog.enabled` is turned off. A reboot vigild asks for (Exit, the
API, the schedule) keeps it fed through the stop for up to 60 s and then
leaves it counting: a reboot that hangs is finished by it.

While armed vigild keeps `/var/run/vigild.watchdog` (the timeout). A
vigild that crashed or was killed leaves it, with the dog still counting
where the driver has the magic close, and S95vigil acts on it: it feeds
the dog through its wait before the next start (5, 30, 120 s), so a
crash restart does not reset the board; it disarms it when it gives up
after a crash loop (a board that rebooted forever would be no easier to
reach) and when it is stopped (a vigild it had to kill, under
sysupgrade). A vigild started with the watchdog turned off disarms what
the last one left. sysupgrade's own keeper (`watchdog_keep`) takes over a
dog whose owner died in its flash phase, as for majestic.

The drivers on vigil's boards:

| Board | Driver | `/dev/watchdog` | Disarm |
|---|---|---|---|
| SSR621Q (infinity2m) | the kernel's `mdrv_wdt` (`CONFIG_MS_WATCHDOG=y`, watchdog core), 0x1F006000, 12 MHz | always (built in, nothing else opens it) | any close stops it: the driver has no `WDIOF_MAGICCLOSE`, so a crash disarms it too (a hang still resets the board); at most ~357 s (32-bit count at 12 MHz) |
| hi3536dv100 | openhisilicon's `open_wdt` (an SP805 at 0x12070000) | kept loaded by `load_hisilicon` on vigil images (other images load it and take it out again); its kernel thread feeds it until vigild opens it | the magic close, with the fixed driver the vigil images build (the SDK's inverts it) |
| hi3520dv200 | openhisilicon's `open_wdt` (SP805 at 0x20040000), installed as `wdt.ko` on vigil images, loaded by `load_hisilicon` | yes, on vigil images | the magic close |

## Configuration: export, import, factory reset

Operation → **Export**, **Import** and **Factory reset** on the screen, `/api/v1/system/config/…`
and `/api/v1/system/reset` in the API ([api.md](api.md#configuration-export-and-import)),
both with the `system` and `users` permissions.

### The export

One file, `vigil-config-<host name>-<YYYYMMDD-HHMM>.tar`, a plain ustar
archive any `tar` lists:

| File | What |
|---|---|
| `manifest.json` | `format` (`vigil-config`), `format_version` (1), `vigil_version`, `config_version` (vigil.yaml's `version`), `platform`, `board` (`BUILD_PLATFORM`), `firmware`, `build`, `hostname`, `mac`, `created` (UTC); `secrets` (`password` or `none`) and with a password `kdf` (`PBKDF2-HMAC-SHA256`, `iterations`, `salt`), `cipher`, `check` and `files_sealed`; `files` (name, size, SHA-256 of each); `included` (counts: cameras, camera and service passwords, users, user passwords, whether root's and the Wi-Fi passphrase are in it), `left_out` (without a password: what was left out), `not_included` |
| `vigil.yaml` | vigil's settings, as the file is written (with each setting's help), every password sealed for the export or left out |
| `vigil.users.yaml` | the groups, the users (name, group, enabled) and their passwords sealed for the export; no `crypt(3)` hash (an import makes new ones) |
| `system.json` | on a system vigild manages: `hostname`, `timezone` (`zone`, `tz`), `ntp_servers`, `interfaces.eth0` (`dhcp`, `address`, `netmask`, `gateway`, `dns1`, `dns2`, `mtu`), `wifi` (`ssid`, `password` sealed, `wlandev`) |

**In it:** the cameras (addresses, logins, names, sub-streams), recording, schedule,
quotas, network storage, DDNS, UPnP, mail, alarm center, QoS, the ports
and servers (API, web, ONVIF, RTSP, NETIP), the screen's settings and
layout, NTP on or off; vigil's users and groups; the host name, time zone,
NTP servers, the Ethernet stanza vigil manages, and the Wi-Fi network and
`wlandev` of the U-Boot environment. With a password also every password:
the cameras', the mail, DDNS and network storage ones, each user's, root's
(only while vigil knows it and it is still root's in `/etc/shadow`) and
the Wi-Fi passphrase.

**Not in it:** recordings, logs, `vigil.key` (never), SSH host keys and
`authorized_keys`, `/etc/shadow` itself, `crypt(3)` hashes, the rest of
the U-Boot environment (MAC, boot settings), which recorder owns the
recording disks, other programs' settings (majestic, crontab).

**Passwords.** With a password typed at export (at least 4 characters;
the default), each password is opened with `vigil.key` and sealed again
with a key derived from that password: `enc:p1:…`, AES-256-GCM, the
field's path as additional data, as [security.md](security.md#configuration-export)
describes. Without one they are left out: the cameras lose their
password, the users theirs, root's stays out.

### Import

Checked first, nothing changed until everything has been read:

- the archive and its manifest (`format`), every file against its
  SHA-256; with a password, the password (a wrong one: "wrong password
  for this export") and the sealed checksums (a file changed since:
  "the export was changed since it was made"), and every value opens;
- the versions: a newer `format_version` or `config_version` is refused
  ("made by a newer vigil … update vigil first"); a newer `vigil_version`
  with the same formats is read, with a warning: settings this vigil does
  not know are left out. An older export is read the way vigild loads an
  older file (defaults for what it lacks);
- another kind of recorder (board, platform) is a warning: check the
  display and recording settings afterwards. Another recorder of the same
  kind (another MAC and host name) is fine; the host name is taken unless
  "Take its host name" is off (`"hostname": false`). The recording disks'
  ownership is not part of the configuration.

The summary says what changes: cameras and users (now and after), users
without a password, root's password, the host name, time zone, NTP
servers, Ethernet and Wi-Fi, ports that move, and in a warning when the
recorder's address may change at the next boot ("After the reboot the
recorder is at 10.0.0.5, not 192.168.1.10: it can only be reached there",
or DHCP instead of a static address).

Applied: the users file is replaced, then `vigil.yaml` (each atomically,
every password sealed with this board's own key); if the settings are
refused (a port another program holds), the users file is put back and
nothing has changed. `api.users` and `api.shadow` (where this board keeps
its accounts) stay this board's. Then root's password, when the export
has it, goes to `/etc/shadow` as the Account page's *System account
password* does; the host name, zone and NTP servers apply at once; the
Ethernet stanza (`net_write`: only the managed lines, without restarting
the interface) and the Wi-Fi settings (`fw_setenv`) are written for the
next boot, and the page offers the reboot. The cameras reconnect with the
imported settings at once.

### Factory reset

Recordings on the disks are never touched by either level.

- **vigil's settings** (`"level": "vigil"`; on the screen a red button
  and a question saying what is lost):
  `vigil.yaml` becomes the image's (`/rom/etc/vigil.yaml`; vigil's
  defaults where there is none), `vigil.users.yaml` has no users, and
  `vigil.key` is made anew (nothing sealed with the old one could be
  used anyway); in force at once. `/etc/shadow` is not touched: root logs
  in as before. With **the network too** (`"network": true`) the
  stanzas in `/etc/network/interfaces.d` become the image's (others are
  removed), `wlanssid` and `wlanpass` are removed (`wlandev`, the
  adapter's driver, stays) and the recorder reboots; the address may then
  change (DHCP).
- **The whole firmware** (`"level": "factory"`, the same): OpenIPC's
  own reset, `firstboot`, which is `sysupgrade -n`: the overlay partition
  (`rootfs_data`) is erased (`flash_eraseall -j`, or the UBI volume
  truncated) and the board reboots into the image as flashed, every
  setting gone (vigil's, the network, SSH keys, root's password: the
  recorder is unclaimed again and `openipc-claim` asks for a password at
  the console). The U-Boot environment (MAC, `wlanssid`, `wlandev`) is not
  on the overlay and stays. vigild stops first as for a reboot (the
  recordings closed), then starts `firstboot` in a session of its own,
  its output in `/tmp/vigil-firstboot.log`; `sysupgrade` stops vigild on
  its way (`S95vigil stop`). If `firstboot` refuses before it erases
  anything, the board reboots with its settings.

**The reset button.** OpenIPC/firmware has a `reset-button` package
(`/usr/sbin/reset-button`, `S96reset-button`): with `button=N` in
`/usr/share/openipc/gpio.conf`, holding the button 5 to 15 s reboots and
15 to 30 s runs the same `firstboot`. The ssr621q image does not include
it (it is not in `ssr621q_lite_defconfig`, and the image has no
`gpio.conf`), so on this recorder the screen and the API are the way to a
factory reset. Where a board has it, the button's reset is the full one
above, without vigild stopping first: the segment being written is cut.

## The system's alarms

The alarm rules ([api.md](api.md#alarms)) take some of their alarms from
what only the system knows; `mgmt.c`'s timer looks once a second, on
OpenIPC firmware (or a test root) only:

| Alarm | How |
|---|---|
| `net_down` | `/sys/class/net/eth0/flags` up and `carrier` not 1, looked at every 2 s. |
| `ip_conflict` | `arping -D -q -c 2 -w 3 -I eth0 <its address>` (busybox) once a minute as a job, while the cable is in: exit 1 is another device answering for the address. Nothing without `arping`. |
| `disk_error` | Every disk's SMART read as a job five minutes after vigild starts and every six hours (not removable ones, not flash); a cached verdict of failing is an alarm, as are the recording directory's own troubles (read-only, not a disk, an error) that the channels report, and each recording target that fails (I/O errors, an error setting it up), named in the detail. |
| `no_disk` | A recording target whose disk is not there (unplugged, not mounted, the share gone), named in the detail, even while its cameras record into the other targets of their group; and a camera whose group has no target left. |
| `login_lockout` | The API's, the web page's and ONVIF's logins (`api.c`) and the NETIP server's: an address locked out after five wrong passwords. |
| `raid_degraded` | md's sysfs read every 5 s ([RAID](#raid)): an array degraded, rebuilding, failed or not running, named in the detail (`md0 degraded`), for as long as one is. |
| `disk_warning` | The same cached SMART verdicts, looked at every minute: a disk whose verdict is Warning (Storage > Disk Maintenance's: reallocated, pending or uncorrectable sectors, command timeouts, interface CRC errors, too hot, an SSD worn out, an attribute once at its threshold) is an alarm of its own, its detail the disk and why (`sda: 8 reallocated sectors, ...`), until the verdict is good again, turns failing (then it is `disk_error`'s) or the disk goes. The verdict's changes are the alarm log's `disk_smart`, a disk gone with its warning on too (`sda: gone`); a start is the event `SMART sda warning`. |
| `nas_lost` | Each share of `nas` that recordings or pictures go to (`record.path`, a recording target that is not read-only, `snapshot.path` under its `/mnt/nas/<name>`), looked at every 2 s: an alarm of its own, its detail the share and why (`office: the server did not answer`), while it is not mounted after its mount failed twice in a row (the first try and the retry 60 s later, so a NAS still booting with the recorder is no alarm), or once after it had been mounted (it dropped), or while it is mounted but its server left two questions in a row unanswered (a TCP connection to its port, 445 for SMB, 2049 for NFS, the options' `port=` when given, every 30 s as a job: the mount itself is never touched, a read on a hard NFS mount whose server went away would wait for ever). Over when it is mounted and answering again, or no longer recorded onto. An FTP share that uploads anything (a channel ticked) is one too while its uploads could not connect or log in twice in a row (the first try and its retry), its detail the why (`cloud: cannot connect to 10.0.0.7:21: no answer`); over when a session gets in again. A share used only for backups raises nothing: a backup says itself that its share is away, and a PC's share that sleeps at night would otherwise be an alarm every night. In the alarm log as `nas_lost` (start with why, stop `office: back`); the events `NAS office lost` and `NAS office back`. |

The rules' mails go through the same queue as the test mail (one
`smtp-test`-like job each, to `alarm_actions.mail_to` when set) and their
posts to the alarm center through the same job as the event feed's. The
buzzer is a GPIO through `/sys/class/gpio` (`sys_gpio.c`) when
`alarm_actions.buzzer_gpio` names one, else the board's own
(`hal_buzzer`; on the SSR621Q NVR GPIO 34, not tried on the board yet).

## Logs

Operation -> **Logs** ([ui.md](ui.md#logs)) and `/api/v1/logs`
([api.md](api.md#logs)) show three logs.

| Log | What | Kept |
|---|---|---|
| System | The firmware's syslog (BusyBox `logread`; vigild's own lines are in it, it runs with `-s`) and the kernel's (dmesg), read when shown, filtered by level and text. The cameras' event starts and stops, alarms that did nothing (no rule, cooldown) and the motion gate's per-camera figures each minute go there only with `VIGIL_DEBUG` set: they are in the alarm log and `GET /api/v1/ai/recorder`, and a few busy cameras' tens of lines a minute left the 64 KiB ring 15 minutes of history. | The firmware's RAM ring only. Export saves it to a disk. |
| Alarm | A camera's events as they start and stop (`motion`, `human`, `face`, `vehicle`, ... as the camera reports them), a camera `offline` (it cannot be reached, or the stream was lost; with why) and back, `rec_failed` (writing failed), `rec_off` (no disk, not a disk, read-only) and back, `disk_full` (`record.on_full: stop`) and room again, `disk_error` (a format failed), `disk_smart` (SMART turned warning or failing, and good again or the disk gone), `disk_bad_sectors` (a surface scan found bad ranges), `no_decoder`, `net_down` (eth0's cable out) and back, `ip_conflict` (another device on the recorder's address) and over, `nas_lost` (a share recorded onto not mounted or not answering, with why) and back, `rec_slow` (a recording disk does not keep up, with its targets) and over (with the pictures it cost). Each with the time, the channel (or none), the type, start / stop, a detail. | vigild: RAM, the disk, a short copy on flash (below). |
| Operation | Who did what: `login` (the screen, the web page, the API; NETIP, RTSP and ONVIF clients too), `login_failed` (with the user name tried, the address, how many in a row), `lockout`, `logout`, `config_saved` (the section and the names of the fields that changed, never a value: `record: path, segment`, `cameras: 2 -> 3 items; [3] host, password, name`), `user_added`, `user_changed`, `user_deleted`, `group_*`, `password_changed`, `reboot`, `shutdown`, `factory_reset`,
`config_export`, `config_import`, `config_reset`, `ptz_preset_set` /
`remove` / `rename`, `alarm_ack` (an alarm acknowledged: its id, or `all: N`), `start` and `stop` of vigild, `disk_format`, `disk_mount`, `disk_unmount`, `rec_takeover` (another recorder's disk taken over: the target), `scan_start` / `pause` / `resume` / `stop`, `smart_selftest`, `network_changed` / `confirmed` / `rolled_back`, `wifi_changed`, `time_zone_set`, `clock_set`, `ntp_servers_set`, `hostname_set`, `log_export`. Each with the user, where from (`screen`, `web`, `api`, `onvif`, `netip`, `rtsp`, `system`) and a detail. | As the alarm log. |

A login through the API is a check of every request: it is logged once
per user and address, and again after a quiet half hour (so are RTSP,
ONVIF and NETIP sessions); a login on the screen or the web page is logged
each time. Every failure is logged; an address that keeps failing is
locked out (logged once per lockout) and its refused attempts are not.

**Where they are kept, and the flash.** The board's NOR flash is 16 MiB
with a jffs2 overlay: a motion event written to it every few seconds
would wear it out in months. So:

- **RAM** first: the newest 1000 alarms and 500 operations, in rings that
  any thread adds to without touching a file.
- **The recording disk**, when there is one: once a second the new
  entries are appended to `vigil-logs/alarms.log` and
  `vigil-logs/operations.log` beside the recording directory, on its disk
  (`record.path` `/mnt/sda1/rec` -> `/mnt/sda1/vigil-logs/`; inside the
  recording directory when it is the disk's top). One line an entry,
  tab-separated; past 2 MiB (alarms) or 512 KiB (operations) a file is
  rotated, 8 and 4 files kept: about 16 MiB and 2 MiB of history. A disk
  that comes later gets what happened meanwhile; one that fails is let go
  (logged) and taken back when it is there again. A format or an unmount
  of that disk (Disk Manager, the API) closes the files first, as it holds
  recording off, so the logs never keep it busy. Mode 0600.
- **The flash**, rarely and small: the newest 200 operations in
  `/etc/vigil-logs/operations-recent.log` (beside `vigil.yaml`), written
  whole and atomically (a new file, fsync, rename) at most every 10
  minutes when something new happened, and at a clean stop (a reboot or
  shutdown from the UI or the API, SIGTERM). The newest 100 alarms go
  to `alarms-recent.log` the same way, but only while there is no disk.
  At most 144 writes of about 30 KiB a day, typically a few.

At the next start the flash copies come back into RAM; with a disk, the
entries it lacks are appended to it, and every entry has an id unique
across boots, so none is there twice. What a crash costs: the last
second on the disk, the last 10 minutes of the flash copy without one.
The audit survives a formatted or swapped recording disk through its
flash copy (the last 200).

**For other parts of vigild.** `oplog_push(user, source, action,
detail)` (`src/core/logs.h`; `NULL` user and source: the thread's
actor, see below) and `alarmlog_push(channel, type, active, detail)`.
Already called: `config_put_json`, `users.c` (users, groups, the system
password), `mgmt.c` (reboot, shutdown, format, mount, unmount, scans,
self-tests, network, time, host name, factory reset), `backup.c`
(`config_export` with the file's name and whether the passwords are in
it, `config_import` when applied or refused with where it came from and
what it brought, `config_reset`; an import or reset is also a
`config_saved` naming the sections that changed), `ptz.c`
(`ptz_preset_set`, `ptz_preset_remove`, `ptz_preset_rename`), the logins
of the API, the zero channel, ONVIF, NETIP, RTSP and the screen, the
screen's logout, the exports. And
`mgmt_fw.c`'s `firmware_upgrade`: "<from> -> <to>" when the upgrade goes
ahead (by whoever confirmed it; ", settings reset" with `-n`), then its
outcome, by the system: "...: failed: <why>" in sysupgrade's words, or
after the reboot "...: done". The actor: whoever takes requests on a thread says who sends
them (`oplog_actor(user, source, address)`: the API's authorization
hook, the zero channel's login, ONVIF, the NETIP and RTSP servers, the
UI bridge for the main thread), so code called from any of them logs the
right user without being told. A secret never goes into a detail.

## On systems vigild does not manage

All of this runs only on OpenIPC firmware (`/etc/os-release` names an
`OPENIPC_VERSION`). On a desktop or a Debian board the pages show what
there is and change nothing; the API answers 409.

## USB Wi-Fi adapters and modems

OpenIPC loads a Wi-Fi or modem driver only when the U-Boot environment's
`wlandev` names a profile: one of `/etc/wireless/usb` (`mt7601u-generic`,
`rt2800usb-generic`, ...) or `/etc/wireless/modem` (`rndis-generic`,
`rndis-e3372h`, `ec25`, ...). `S40network` runs the profile at boot (it
loads the module, maybe switches the modem's USB mode) and then brings the
interface up. A plugged adapter without its profile has no driver and no
interface, so vigild looks at the USB devices themselves: each
interface's `modalias` (`/sys/bus/usb/devices/*/modalias`) is matched
against the firmware's `modules.alias`, which names only drivers this
firmware has. A Wi-Fi adapter's profile is the `-generic` one that loads
its module (the others are cameras' own radios, powered through their
GPIOs); a modem's is one that names its USB id (`usb_modeswitch -v -p`,
`usbserial vendor= product=`, `new_id`), else one that loads its driver.
Joining a network with a new adapter sets `wlandev` with `wlanssid` and
`wlanpass`, runs `/etc/wireless/usb <profile>` and waits for the
interface; from then on the firmware starts it at every boot. Wi-Fi and
modem share `wlandev`. A QMI modem (`qmi_wwan`) is recognised, but no
profile of this firmware names one.

## What the firmware needs

Found on the ssr621q image (`ssr621q_lite`, OpenIPC/firmware branch
`vigil-yaml` at 932f160) and its kernel:

| Feature | Needs | On ssr621q |
|---|---|---|
| Ethernet | busybox `ifup`/`ifdown`, `udhcpc`, `ip` | there |
| IP aliases, VNIC | busybox `ip` (`addr add ... label`), `arping` | `ip` there; `arping` not checked on this image (VNIC takes no address without it) |
| Wi-Fi | mac80211, a driver, `iw`, `wpa_supplicant`, `wpa_passphrase` (used by `wlan_conf`) | there: mac80211, `mt7601u` and `rt2800usb` as modules, `iw`, `wpa_supplicant`, `wpa_passphrase` |
| LTE | modem drivers (`rndis_host`, `cdc_ether`, `cdc_ncm`, `qmi_wwan`, `option`, `usbserial`) | there, as modules |
| Mail, DDNS, alarm center | `curl` with TLS and SMTP | there (libcurl-openipc, mbedTLS) |
| Format ext4 | `mkfs.ext4` (e2fsprogs) | there, with `e2fsck` and `tune2fs`; ext4 is a module |
| Format exFAT | `mkfs.exfat` | there (exfatprogs) |
| Format FAT32 | busybox `mkfs.vfat` | there |
| SATA disks | the SATA host module | loaded at boot |
| RAID | md (`md_mod`, `raid0`, `raid1`, `raid10`, `raid456` modules, loaded by vigild) and `mdadm` | the `vigil` package's RAID option (`BR2_PACKAGE_VIGIL_RAID`), on in `ssr621q_lite` and `hi3536dv100_lite` |
| SMB storage | the `cifs` module with SMB2/3 | there, as a module |
| NFS storage | NFS v3 (`nfsv3`, loaded by vigild; mounted with `addr=`, `nolock`, `vers=3`) | there, as a module |
| RTC | `hwclock` and `/dev/rtc0` | `hwclock` there; `CONFIG_MS_RTC=y` |
| NTP | busybox `ntpd` | there |
| Firmware upgrade | `sysupgrade` (OpenIPC's), `gzip`, `tar`, `md5sum`, `head`, `tail`, `od`; `curl` for the build index; `xzcat` to read the new build's name first (the squashfs is not mounted: this kernel has no loop device) | there |

Older images (before those firmware changes) lack Wi-Fi, the modem
drivers, `mkfs.ext4`, NFS v3 and SMB2/3; the pages then say what is
missing: a kernel without `CONFIG_CIFS_SMB2` answers SMB2's `vers=2.1`
with "Unknown vers=" in its log, and vigild then mounts with SMB1 and
says so; without `nfsv3`, the NFS line names `CONFIG_NFS_V3`.
