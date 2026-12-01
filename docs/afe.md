# Analog front end (AFE): the DVR decoder chips

On a DVR board, the analog cameras do not reach the SoC directly. A video
decoder chip sits on an I2C bus: it takes four or eight analog inputs (CVBS,
AHD) and sends them to the SoC's video capture as BT.656 byte streams, on two
or four output ports. Each port carries one, two or four inputs
time-multiplexed. `src/platform/afe/` drives these chips without any SoC
knowledge. It finds the chips, says what each one can do, sets every input's
format and every port's multiplexing, and reads back what is coming in. The
platform opens the bus and wires the ports to its capture unit.

It covers the Nextchip decoders that recorder boards carry: NVP6114,
NVP6134(C), NVP6158C, NVP1914, NVP1918 and NVP1918C. Every register value
comes from the chips' datasheets; the citations in the code give PDF page
numbers. **None of it has run on hardware yet** ([Verified](#verified)).

## Layout

| File | What |
|---|---|
| `afe.h`, `afe.c` | the interface; the formats; identification; register access with a bank cache |
| `afe_i2c_linux.c` | transports: HiSilicon's `/dev/gpioi2c`, Linux `/dev/i2c-N` |
| `afe_nvp6134.c` | NVP6134C, and the register layout it shares with the NVP6158C (`nvp_uni_*`) |
| `afe_nvp6158.c` | NVP6158C |
| `afe_nvp6114.c` | NVP6114 |
| `afe_nvp19xx.c` | the 960H CVBS family's shared driver |
| `afe_nvp1914.c`, `afe_nvp1918.c` | NVP1914; NVP1918 and NVP1918C (variant data) |
| `afe_nvp_tables.c` | **generated** whole-chip register tables (see [Tables](#tables)) |
| `tools/afe_demo/afe_demo.c` | command-line tool for a board |
| `tests/test_afe.c` | host tests on a fake I2C bus |

CMake builds `vigil_afe` (static library) and `afe_demo` on every platform:
plain C11 plus two Linux ioctls. No platform links the library yet.

## Interface

- **Bus.** An `afe_bus_t` is an `afe_i2c_ops_t` (register read and write at
  a 7-bit address) plus its context. `afe_i2c_open_gpioi2c()` is HiSilicon's
  bit-banged bus. Its ioctl takes the 8-bit address in bits 31:24, the
  register in 23:16 and the value in 7:0 (OpenIPC/openhisilicon,
  `kernel/gpio_i2c`). It cannot detect a missing device: a read from one
  returns 0xFF. `afe_i2c_open_dev()` opens Linux i2c-dev and reads with one
  `I2C_RDWR` (repeated start). The drivers handle bank selection through
  register 0xFF. Each device caches the bank it last selected, so polling
  costs one read.
- **Finding chips.** `afe_probe(bus, devs, max)` scans 0x30–0x33 (pins
  SA1/SA0: `0 1 1 0 0 SA1 SA0`, the same figure in all six datasheets). It
  identifies each chip by DEV_ID at 0xF4 and REV_ID at 0xF5. It reads bank
  0 first (NVP6134C 0x90, NVP6158C 0xA0), then bank 1 (NVP1918 0x80,
  NVP1914 0x81, NVP1918C 0x82, NVP6114 0x83). Each chip found becomes an
  `afe_dev_t`. An 8-channel board made of two 4-channel chips gives two
  devices. `afe_identify()` checks a single address; `afe_name()` gives the
  name with its revision.
- **What a chip can do.** `dev->caps` (`afe_caps_t`) gives:
  - inputs and ports;
  - `in_fmts`, the formats its inputs accept, and `partial_fmts`, those whose
    setup the datasheet leaves incomplete;
  - `detect_fmts`, the formats detection can tell apart;
  - `mux_mask` (1|2|4 inputs per port) and `half_width` (X-format: 720N and
    1080N pictures);
  - `one_format`, set when every input must run the same format;
  - output clocks;
  - audio inputs (voice + mic) and outputs.

  `afe_outputs(dev, in, out, max)` lists the pictures a port can make of one
  input format.
- **Setting up.** Call `afe_init()`, then `afe_set_inputs(dev, fmts[])` with
  every input at once (`afe_set_input()` sets one). After that,
  `afe_set_port(dev, port, &cfg)`: `cfg` lists the inputs in slot order,
  `mux`, `half`, and `dual_edge` for an SoC that samples on both clock edges.
  A port's clock follows the formats of its inputs, so set the inputs first.
  `afe_set_inputs()` writes the configured ports again afterwards, because
  the chips' mode tables overwrite them. If a port can no longer carry its
  inputs, `afe_set_inputs()` refuses (`AFE_ECOMBO`) and writes nothing.
  `afe_port_rate_khz()` gives a port's byte rate without writing anything.
  `afe_setup(devs, n, fmt, mux, half, &failed)` is the common DVR case in a
  single call: every input of every chip gets `fmt`, and port p of each chip
  carries inputs p·mux … p·mux+mux−1.
- **Reading back.** `afe_detect(dev, in, &st)` fills in the detected format,
  `novideo`, `locked` and `guessed`. `afe_video_loss(dev, &mask)` reads one
  register (bit n = input n has no video), which is cheap enough to poll
  every second.
- **Errors** are negative: `AFE_EIO`, `AFE_EINVAL`, `AFE_EUNSUP` (the chip
  does not support it), `AFE_ECOMBO` (each part is supported, but not
  together). `afe_strerror()` turns them into text.

## Formats

One vocabulary (`afe_fmt_t`, `afe_fmt_info()`) covers inputs and the
pictures made of them. The `name` column is the short form meant for the
Mode feature's columns.

| id | name | label | picture | fps |
|---|---|---|---|---|
| `cvbs_ntsc_d1` | D1 | CVBS NTSC D1 | 720×480i | 29.97 |
| `cvbs_pal_d1` | D1 | CVBS PAL D1 | 720×576i | 25 |
| `cvbs_ntsc_960h` | 960H | CVBS NTSC 960H | 960×480i | 29.97 |
| `cvbs_pal_960h` | 960H | CVBS PAL 960H | 960×576i | 25 |
| `ahd_720p25` / `30` / `50` / `60` | 720P | AHD 720P25 … | 1280×720 | 25/30/50/60 |
| `ahd_1080p25` / `30` | 1080P | AHD 1080P25 … | 1920×1080 | 25/30 |
| `ahd_3m18` | 3MP | AHD 3M18 | 2048×1536 | 18 |
| `ahd_4m15` | 4MP | AHD 4M15 | 2560×1440 | 15 |
| `ahd_5m12` | 5MP | AHD 5M12.5 | 2592×1944 | 12.5 |
| `ahd_720n25` / `30` | 720N | AHD 720N25 … | 640×720 | 25/30 |
| `ahd_1080n25` / `30` | 1080N | AHD 1080N25 … | 960×1080 | 25/30 |

720N and 1080N are not input formats. They are the half-width pictures that
an X-format port (`half`) makes of 720P and 1080P inputs (NVP6134C/6158C
only). The datasheets give only PAL-B/D/G/H/I and NTSC-M recommended
values, so PAL-M, PAL-N, NTSC-4.43 and PAL-60 are left out. CIF and the
Y/C-only port modes of the CVBS chips are left out too.

## Support matrix

✓ means set from a complete datasheet recipe. **P** means partial: written
as far as the datasheet documents it, and expected to need work on hardware
(reasons below the table). – means the chip does not take that format.

| format | NVP6114 | NVP6134C | NVP6158C | NVP1914 | NVP1918 | NVP1918C |
|---|---|---|---|---|---|---|
| CVBS NTSC/PAL D1 | P¹ | – | – | ✓ | P⁵ | ✓ |
| CVBS NTSC/PAL 960H | P¹ | P² | P⁴ | ✓ | ✓ | ✓ |
| AHD 720P25/30 | ✓ | ✓ | P⁴ | – | – | – |
| AHD 720P50/60 | – | ✓ | – | – | – | – |
| AHD 1080P25/30 | – | ✓ | P⁴ | – | – | – |
| AHD 3M18/4M15/5M12.5 | – | P³ | – | – | – | – |
| 720N / 1080N output | – | ✓ | ✓ | – | – | – |
| one format per chip | yes | no | no | yes | yes | yes |
| inputs / ports | 4 / 2 | 4 / 2 | 4 / 2 | 4 / 4 | 8 / 4 | 8 / 2 |
| mux per port | 1, 2 (AHD); 1, 2, 4 (SD) | 1, 2, 4 | 1, 2, 4 | 1, 2, 4 | 1, 2, 4 | 1, 2, 4 |
| output clocks, MHz | 27/36, 54/72, 108/144 | 37.125, 74.25, 148.5, 297 (dual edge) | same as 6134C | 36, 72, 144 | 36, 72, 144 | 36, 72, 144 |
| detection | SD standard, 720P25/30 | classifier: SD, 720P, 1080P | same, guessed⁴ | NTSC/PAL | NTSC/PAL | NTSC/PAL |
| audio in (voice+mic) / out | 8+1 / 1 | 4+1 / 1 | 4+1 / 1 | 4+1 / 1 | 8+2 / 1 | 8+1 / 1 |

1. **NVP6114 SD.** The register map gives whole-chip values for AHD 720P30
   and 720P25 only. For SD the driver resets the chip to its defaults and
   then sets VIDEO_FORMAT, AHD_DATA_EN, AHD_MD, HAR_MODE, STD_MODE_SEL and
   AUD_ENABLE as their descriptions say. VIDEO_FORMAT gets the values the
   other Nextchip datasheets use (0xA0 NTSC, 0xDD PAL).
2. **NVP6134C SD.** Table 7.1 (p87) gives a full SD setting through its
   SD_2EX modes. It does not say what output width that produces, and
   Table 2.1 lists both 720 and 960.
3. **NVP6134C 3M/4M/5M.** Only Table 2.1's mode codes are written (SPL_MD 4,
   AHD_MD 4). p88 says to contact Nextchip for the rest, so no clocks and no
   subcarrier values are set. Their port byte rate is taken as 1080P's,
   because p25 pairs 3M_NRT with 1080P on one 297 MHz port.
4. **NVP6158C**: see [The NVP6158C gap](#the-nvp6158c-gap).
5. **NVP1918 D1.** The SH720 difference table (p118) lists bank 0 registers
   for channels 1–4 only. Channels 5–8 get the same values 0x80 higher,
   which is how the chip's recommended tables repeat bank 0 (p116) and how
   the NVP1918C's table writes them ("0x10 / 0x90", p108). This is an
   inference.

**One format per chip.** The NVP1914, NVP1918 and NVP1918C datasheets give
their setting as whole-chip "Recommended Register Setting" tables: NTSC or
PAL, plus the 960H↔SH720 differences. So a chip runs one standard and one
width on all its inputs. On the NVP6114, the AHD mode (bank 3 0x5C, p95) is
one register for the whole chip. Only the NVP6134C and NVP6158C set each
channel on its own (EACH_REG_SET, p60). Asking a one-format chip for mixed
formats returns `AFE_ECOMBO`.

## How each chip is set

- **NVP6134C.** `afe_init` sets EACH_REG_SET = 0xF, CH_RST on, PD_DEC off
  and the video AFEs powered. Each channel then gets one row of
  Table 7.1/7.2 (p87):
  - bank 0: 0x08+ch (AUTO/VIDEO_FORMAT), 0x81+ch (SD_MD/AHD_MD), 0x85+ch
    (SPL_MD);
  - bank 1: 0x84+ch (ADC_CLK), 0x8C+ch (DEC/PRE_CLK);
  - bank 9: 0x50+4·ch … (FSC).

  Each clock is given as a range of phases; the driver uses the first phase
  of each range. Ports (bank 1):
  - VPORT_x_SEQy at 0xC2–0xC5, with +8 for an H-half picture;
  - CH_OUT_SEL at 0xC8[7:4] and 0xC9[3:0];
  - VCLK/VDO enables at 0xCA;
  - clock select and delay at 0xCD/0xCE (default delay 6).

  The datasheet contradicts itself in two places:
  - Table 2.1 (p12) gives AHD_MD 7/6 for 720P25/30. Table 7.1 gives the
    _EX modes B/A, sampled at 37.125 MHz. Table 7.1 is the only recipe that
    includes the clocks, so the driver uses it.
  - Table 2.6 (p22) swaps the CH_OUT_SEL nibbles. The register map (p45)
    and the register description (p78) agree with each other, so the driver
    follows them.
- **NVP6114.** AHD 720P30/25 writes the register map's 30P or 25P column:
  969 registers in banks 0–4, reserved ones included (p37–p58). Ports (bank
  1):
  - VPORT at 0xC0–0xC3;
  - CH_OUT_SEL1 at 0xC8[3:0] and CH_OUT_SEL2 at [7:4];
  - VDO enables at 0xCA;
  - VCLK at 0xCC/0xCD (p79–p80).

  An AHD port carries one or two inputs (72 or 144 MHz), never four.
  Detection reads SD_DET, 30P_DET, 25P_DET and AUTO_NT (bank 1 0xEC–0xEF,
  p85–p86).
- **NVP1914/1918/1918C.** The NTSC or PAL recommended table is written,
  then the 960H or SH720 difference table. All of them are generated from
  the datasheets. Ports use VPORT at 0xC0–0xC7 (values 0–7 on the 8-input
  chips), CH_OUT_SEL in 0xC8/0xC9 nibbles, VDO enables at 0xCA and VCLK at
  0xCC–0xCF. Every port runs at 36 MHz per channel. The NVP1918's 4-channel
  D1 mode runs at 144 MHz: the CH_OUT_SEL code (p99) and the clock steps
  say 144, although section 2.10.3 (p20) says 108. Detection reads NOVID
  (0xD8), H_LOCK (0xEE) and Auto_NT (0xEF, plus 0xF0 for channels 5–8).

## The NVP6158C gap

The NVP6158C datasheet documents identification, status and the output
ports. These use the NVP6134C's addresses, so `nvp_uni_*` drives both
chips. It does **not** document format setup or detection:

- The register map lists SD_MD/AHD_MD at bank 0 0x81–0x84 and EACH_REG_SET
  at 0x80 (p38), but never describes them.
- It has no input-format table.
- It calls banks 5–13 "not for users" (p47) and refers to a Guide Note
  (p82) that the datasheet does not include.

What the driver does:

- It writes VIDEO_FORMAT/AUTO (0x08–0x0B) with the values p48 gives.
- It writes SD_MD/AHD_MD with the NVP6134C's codes. The register and its
  fields are the same in both maps, but the codes are unverified for this
  chip.
- It writes nothing else: SPL_MD (0x85+) is not in this map, and the clock
  and subcarrier registers are undocumented. As a result 3M, 4M, 5M and 8M
  are not offered, and 720P50/60 is not in this chip's feature list.
- Detection reads the NVP6134C's classifier (bank 5+ch, 0xF0) and reports
  the result as `guessed`.

Every NVP6158C format is therefore marked partial.

## Verified

- **On hardware, through the vendor's driver only:** a Xiongmai
  Hi3520DV200 DVR with an NVP6134 at 8-bit address 0x60, DEV_ID 0x90, ran
  AHD 720P25 over BT.656 2-mux 720P (OpenIPC/vigil#29). The vendor's
  `open_nvp6134_ex` module set it up. NOVID (bank 0 0xA8) changed from
  0x0F to 0x0E when a camera was plugged into input 1. `test_afe` uses
  those values for its detection checks.
- **The drivers here have not run on any board.** They are checked on the
  host only, against the datasheets' values (`tests/test_afe.c`, every
  check citing its page). `afe_demo` cross-compiles with the OpenIPC musl
  ARM toolchain.
- **When the NVP6134 shows no picture with this driver,** suspect the
  vendor's setup first. On the same board, its 720P path also writes many
  registers in banks 5–8, 9 and 0x11 that the datasheet calls not for
  users (p50). It also writes AHD_MD 7 with clocks Table 7.1 does not
  list. This driver writes neither.

## Tables

`scripts/afe/nvp_tables.py` generates `afe_nvp_tables.c` from the
datasheets converted to Markdown (`<!-- page N -->` markers). It reads the
"Recommended Register Setting" grids (NVP1914 9.1/9.2/9.4/9.5, NVP1918
9.1/9.2/9.4/9.5, NVP1918C 8.1/8.2/8.4) and the NVP6114 register map's
Def./30P/25P columns, including the reserved-register grids. Read-only
cells and the bank select register are skipped. Each table's comment names
the section and pages it came from.

```sh
python3 scripts/afe/nvp_tables.py dump <chip>.md            # every parsed row, JSON
python3 scripts/afe/nvp_tables.py c <md dir> > src/platform/afe/afe_nvp_tables.c
```

The datasheets are not in this repository.

## afe_demo

```sh
afe_demo [-g /dev/gpioi2c | -i /dev/i2c-N] probe       # chips, capabilities
afe_demo setup ahd_720p25 2                            # every chip: inputs + 2-mux ports
afe_demo set 0 ahd_720p25                              # chip 0, every input
afe_demo port 0 0 0,1 ahd_720p25                       # chip 0 port 1: inputs 1,2
afe_demo status                                        # loss and detected format per input
afe_demo watch                                         # video loss once a second
afe_demo rd 0 0 0xA8                                   # raw register (chip, bank, reg)
```

Each run starts with no state. A port's clock follows its inputs' formats,
so `port` takes their format when `set` ran in an earlier invocation.

## Wiring it into hi3520dv200 (next step)

`hi_video_pipe.c` currently sets the NVP6134 through the vendor module
(`/dev/nc_vdec`, `ad_setup()`). It finds the chip through `/dev/gpioi2c`
(`hi_video_pipe_ad_present()`, which reads bank 0's 0xF4 at the four
addresses). The AFE replaces both:

1. `afe_i2c_open_gpioi2c(&bus, NULL)`. The board loads `gpioi2c` (OpenIPC's
   `open_gpio_i2c`) and no longer loads `nvp6134_ex`: two drivers on the
   chip would fight over the bank register.
2. `n = afe_probe(&bus, devs, AFE_MAX_CHIPS)`. This replaces
   `hi_video_pipe_ad_present()`, and also finds the NVP6114, whose ID lives
   in bank 1 (the current check reads bank 0 only).
3. `afe_setup(devs, n, fmt, 2, 0, &failed)`. `fmt` comes from the Mode
   feature (today `AFE_FMT_AHD_720P25`). This gives each chip port 1 =
   inputs 1,2 and port 2 = inputs 3,4. On an NVP6134 that writes
   VPORT_1_SEQ 0x10, VPORT_2_SEQ 0x32, CH_OUT_SEL 2/2 and 148.5 MHz, which
   is what the vendor module's `SET_OUTPORTMODE` with chid 0/1 produces and
   what VI's `dev_attr_720p_2mux()` expects. This replaces `ad_setup()`. It
   runs where `ad_setup()` runs now, before `vi_up()`.
4. VI's per-input picture size (`VI_CHN_ATTR_S`, VPSS/VENC sizes) comes
   from `afe_fmt_info(fmt)` instead of the fixed 1280×720.
5. Once a second, `afe_video_loss()` on each chip gives the "no video"
   state per input for the channel status. When the Mode feature
   auto-detects formats, `afe_detect()` reads the incoming format.

The NVP6114 boards (whose module takes its mode as load parameters today)
go through the same five steps.
