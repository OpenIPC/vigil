# Analog front end (AFE): the DVR decoder chips

On a DVR board, the analog cameras do not reach the SoC directly. A video
decoder chip sits on an I2C bus: it takes four or eight analog inputs (CVBS,
AHD, TVI, CVI) and sends them to the SoC's video capture as BT.656 byte
streams, on two or four output ports. Each port carries one, two or four
inputs time-multiplexed. `src/platform/afe/` drives these chips without any
SoC knowledge. It finds the chips, says what each one can do, sets every
input's format and every port's multiplexing, and reads back what is coming
in. The platform opens the bus and wires the ports to its capture unit.

It covers the Nextchip decoders that recorder boards carry: NVP6114,
NVP6124, NVP6124B, NVP6114A, NVP6134(C), NVP6158C, NVP1914, NVP1918 and NVP1918C,
Techpoint's TP2823, TP2802C/D, TP2822, TP2825B, TP2850/TP9950,
TP2860/TP9951, TP2855, TP2815 and TP9930 ([Techpoint](#techpoint)),
Nextchip's newer NVP6158 (4-port), NVP6168C, NVP6168, and the MIPI CSI-2
parts NVP6188 and Jaguar1 (NVP6324)
([Nextchip's newer parts](#nextchips-newer-parts-nvp6168-nvp6158-nvp6188-jaguar1)),
and the Techwell (Intersil, now Renesas) CVBS decoders of the pre-HD
DVRs: TW2864, TW2865, TW2866, TW2868, TW2960, TW2964 and TW2968
([Techwell](#techwell-tw286x-tw296x)). Two kinds of source go into it
([Sources](#sources)):

- **the datasheets** for identification, status and the output ports (the
  citations in the code give PDF page numbers);
- **the vendors' own drivers** for format set-up and detection, which the
  datasheets leave incomplete, contradict themselves on, or (NVP6158C) leave
  out; for the NVP6124(B) and the TP2823, of which no datasheet was found,
  for everything. Their register facts (bank, register, value, order, pauses) are read
  out of their source by `scripts/afe/nvp_vendor.py` and kept as tables;
  none of their code is copied (most of it is GPL-2.0 vendor code).

**On hardware: the NVP6134C at AHD 720P25, 2-mux, on one board**; the
other chips and formats have not run ([Verified](#verified)).

## Sources

| chip | set-up and detection from | cross-checked with |
|---|---|---|
| NVP6134C | Nextchip's `nvp6134_ex` (170306), the driver that ran the Xiongmai Hi3520DV200 board: [OpenIPC/openhisilicon](https://github.com/OpenIPC/openhisilicon) `kernel/nvp6134c` (commit 396a491), `video.c` `nvp6134_set_chnmode()`, `nvp6134_set_portmode()`, `eq.c` `eq_init_each_format()` | [4e4o/nvp6134_ex](https://github.com/4e4o/nvp6134_ex) 081ebbf (driver 17.03.20.01): byte-identical tables from the generator |
| NVP6158C | Nextchip's NVP6158 driver as Rockchip ships it: [rockchip-linux/kernel](https://github.com/rockchip-linux/kernel) `develop-5.10` 95a3ad8, `drivers/media/i2c/nvp6158_drv` (`nvp6158_set_chnmode()`, its EQ table `nvp6158_video_eq_table.h` at distance 0, `nvp6158_video_decoder_init`, `nvp6158_set_portmode`, `nvp6158_video_fmt_det`, `nvp6158_arrVfcType`) | Nextchip's raptor3 SDK copy, [LanceJch/nvp6158](https://github.com/LanceJch/nvp6158) b2eef74: same structural registers (0x81/0x85, clocks, scalers) |
| NVP6114 | HiSilicon's Hi3520DV200 MPP 1.0.5.0 `mpp/extdrv/nvp6114` (`nvp6114_ex.ko`), in [hi35xx/hi35xx-buildroot](https://github.com/hi35xx/hi35xx-buildroot) 0f39440 `package/himpp/himpp-hi3520dv200/hi3520dv200-mpp-1.0.5.0.tgz` | byte-identical copies in [lishaoliang/opendvr](https://github.com/lishaoliang/opendvr) 19107b6 and [thatking/hisilicon_mpp](https://github.com/thatking/hisilicon_mpp) 5da2d36; a board vendor's variant, [wigewige/nvp6114-driver](https://github.com/wigewige/nvp6114-driver) a746c88 |
| NVP6124 | HiSilicon's Hi3521A SDK V1.0.5.0 `mpp/extdrv/nvp6124` (Nextchip's driver 0.4.5, "NVP6124&NVP6114A Test Driver 2015.7.28"), as [OpenIPC/openhisilicon](https://github.com/OpenIPC/openhisilicon) `kernel/nvp6124/hi3521a` carries it (30bfcf7): `video.c` `nvp6124_{ntsc,pal}_common_init()`, `nvp6124_each_mode_setting()`, `nvp6124_set_portmode()`, `nvp6124_set_clockmode()`, `video_fmt_det()`, `nvp6124_getvideoloss()`; the SDK's `sample_comm_vi.c` for how the Hi3521A uses its ports | byte-identical copy in [LyndonXu/Project](https://github.com/LyndonXu/Project) 10d5efd `mpp/extdrv/nvp6124`; [NexellCorp/linux_kernel-4.4.x](https://github.com/NexellCorp/linux_kernel-4.4.x) be4b97b `drivers/media/i2c/nvp` (the same IDs and status registers) |
| NVP6124B | Rockchip's port of Nextchip's driver for it, [rk3288-dev/android_kernel_firefly_rk3288](https://github.com/rk3288-dev/android_kernel_firefly_rk3288) 9446799 `drivers/media/platform/rk-cif/nvp6124/nvp6124b.c` (`nvp6124b_common_init()`, `nvp6124_each_mode_setting()` with `chip_id` `NVP6124B_R0_ID`, `nvp6124b_syncchange()`, `nvp6124b_set_portmode()`) | Nexell's driver above (`nvp6124B_reg.h`: other bank tables, [Discrepancies](#discrepancies)) |
| NVP6114A | Xiongmai's stock firmware for the AHB7004T-MH-V2 (Hi3520DV300), V4.03.R11.7601 (2020): its `Sofia` reads DEV_ID 0x85 as chip type 9 (0x32ab3c), runs the NVP6124's driver table for it (`fvideo_register`, 0x315a94) and its own `nvp6114a_set_portmode` (0x324774) for the ports, choosing the port mode per recorder mode (its NVP6124-family init, 0x32ab64) | the Hi3521A SDK's NVP6124 driver above: `nvp6124_drv.c` (one `chip_id` test for both, `nvp6114a_set_portmode` called where the NVP6124 takes `nvp6124_set_portmode`), `video.c:610` `nvp6114a_set_portmode` |
| TP2823 | HiSilicon's Hi3521A SDK V1.0.5.0 `mpp/extdrv/tp2823` (Techpoint's "TP2802 Linux Module" 0.3.4, which also drives the TP2802C/D and TP2822), openhisilicon `kernel/tp2823/hi3521a` (30bfcf7): `tp2802_comm_init()`, `TP282x_output()`, `tp2802_set_video_mode()`, `tp282x_SYSCLK_V1/V2()`, `TP2823_{V1,PAL,NTSC}_DataSet()`, the watchdog thread (`TP2802_watchdog_deamon`: detection and what it sets per format), `TP2802_SET_IMAGE_ADJUST` | byte-identical copy in LyndonXu/Project `mpp/extdrv/tp2823`; JUAN's DVR application, [dulton/FNF_Project1](https://github.com/dulton/FNF_Project1) 661d005 `hidvr-git/app/hdtvi_drv.c` (the same TP2823 set-up; calls its SD 960H); [OpenIPC/ipctool](https://github.com/OpenIPC/ipctool) `src/decoders.c` (the ID at 0xFE/0xFF) |
| TW2864 | HiSilicon's Hi3515 SDK `extdrv/tw2864`, [bluhbluh/Hi3515-SDK](https://github.com/bluhbluh/Hi3515-SDK) 60532d3 (`tw2864_device_video_init()`) | Linux's [solo6x10](https://github.com/torvalds/linux/blob/master/drivers/media/pci/solo6x10/solo6x10-tw28.c) `solo6x10-tw28.c` (IDs, picture registers); the datasheet (FN7745) |
| TW2865, TW2868, TW2960 | HiSilicon's Hi3520DV200 MPP `extdrv/tw2865`, `tw2868`, `tw2960`, as [OpenIPC/openhisilicon](https://github.com/OpenIPC/openhisilicon) `kernel/tw2865`, `kernel/tw2868`, `kernel/tw2960` carry them (f8b6d46): `*_comm_init()`, `*_video_init(norm)`, the work modes | Grain Media's GM8136 SDK, [wafgo/gm8136_sdk](https://github.com/wafgo/gm8136_sdk) 34d0399 `front_end/decoder/intersil/tw2865_lib.c`, `tw2868_lib.c`; JUAN's [dulton/hidvr-git](https://github.com/dulton/hidvr-git) 964b614 `app/bsp/ad_tw2868.c`; the datasheets (FN7746, FN7796, FN7942) |
| TW2866 | the TW2865's (no SoC SDK driver found; its register map is the TW2865's plus 0x4C-0x5F) | JUAN's `app/bsp/ad_tw2866.c` and Allwinner's [radxa/allwinner-bsp](https://github.com/radxa/allwinner-bsp) 2045a3c `drivers/vin/modules/sensor/tw2866.c` (ID 0xC8, the same standard and cropping values); the datasheet (FN7747) |
| TW2964, TW2968 | Grain Media's GM8136 SDK above, `tw2964_lib.c`, `tw2968_lib.c` (`tw29*_{ntsc,pal}_{720h,960h}_4ch()`) | the datasheets (FN8288, TW2968's) |
| TP2802C/D, TP2822 | the TP2823's driver above: `tp2802_comm_init()` per `id[]` (TP2802C 0x0200, TP2802D 0x0201, TP2822 0x2200), `tp2802_set_video_mode()`, `tp282x_SYSCLK_V1()` (TP2822/23 only), the watchdog's per-chip branches | [yanggungg/trunk_gtk4_dev](https://github.com/yanggungg/trunk_gtk4_dev) 69386ca `driver.nt9833x.ipxp5/decoder/tp2802` (Techpoint 0.1.6 for Novatek NT9833x: the same TP2802C/D load, without the TP2802C's 0x06 0xC0 and with other TP2802D values) |
| TP2825B, TP2850 (TP9950), TP2860 (TP9951) | Techpoint's TP2825B driver 0.0.8 as ArtInChip ships it, [artinchip/luban](https://github.com/artinchip/luban) 13fa021 `source/linux-5.10/drivers/media/i2c/tp2825b` (`tp2825bx.c`, `tp2825b_tbl.c`, `tp2802_def.h`) and `include/uapi/video/tp2825B.h`: `tp2802_comm_init()`, `TP2825B_output()`/`TP2850_output()`/`TP2860_output()`, `tp2802_set_video_mode(mode, ch, std)`, the `*_DataSet()` and `*_SYSCLK_*()` tables, the watchdog's detection, `TP2802_SET_IMAGE_ADJUST` | rockchip-linux/kernel `techpoint_tp2855.c` "def ahd config" (the AHD 720P/1080P values, equal); `techpoint_dev.c` (TP9950 = ID 0x50 "tp2850", TP9951 = 0x60 "tp2860") |
| TP2855, TP2815, TP9930 | Rockchip's techpoint driver, [rockchip-linux/kernel](https://github.com/rockchip-linux/kernel) `develop-5.10` 95a3ad8 `drivers/media/i2c/techpoint`: `techpoint_dev.c` `check_chip_id()` (IDs, output each is driven with; the TP2815 runs the TP2855's code), `techpoint_tp2855.c` `tp2855_set_channel_reso()`/`tp2855_get_channel_reso()`, `techpoint_tp9930.c` `common_setting_148M_*` and `tp9930_get_channel_reso()` | the same tree's standalone `drivers/media/i2c/tp2855.c` (MIPI only too) |
| NVP6158 (4-port), NVP6168C, NVP6168, NVP6188, Jaguar1 | Rockchip's copies of Nextchip's drivers: [Nextchip's newer parts](#nextchips-newer-parts-nvp6168-nvp6158-nvp6188-jaguar1), "Sources" | the raptor3 SDK copy (LanceJch/nvp6158) for the IDs |
| NVP1914, NVP1918, NVP1918C | Grain Media's GM8136 SDK, [wafgo/gm8136_sdk](https://github.com/wafgo/gm8136_sdk) 34d0399, `module_2015-01-09/front_end/decoder/nextchip/nvp19*_lib.c` (the `*_{ntsc,pal}_{720h,960h}_4ch()` mode functions) | HiSilicon's Hi3521 SDK `nvp1918_ver0.6.0`, [crushonme/extdrv_hi3521](https://github.com/crushonme/extdrv_hi3521) 8df5abb; JUAN's DVR code, [dulton/hidvr-git](https://github.com/dulton/hidvr-git) 964b614 `app/bsp/ad_nvp1108*`: the same register values outside the ports |

Where a vendor value and a datasheet value differ, the vendor's wins: it is
what shipped on boards (and, for the NVP6134C, what ran on ours). Each
difference that matters is listed under [Discrepancies](#discrepancies).

## Layout

| File | What |
|---|---|
| `afe.h`, `afe.c` | the interface; the formats; identification; register access with a bank cache; `nvp_run_chops()`, the runner of the set-up tables |
| `afe_i2c_linux.c` | transports: HiSilicon's `/dev/gpioi2c`, Linux `/dev/i2c-N`; `afe_sleep_ms()` |
| `afe_nvp6134.c` | NVP6134C, and the port/status layout it shares with the NVP6158C (`nvp_uni_*`) |
| `afe_nvp6134_coax.c` | NVP6134C: the cameras' controls up the coax ([Coax](#coax-the-cameras-controls)) |
| `afe_nvp6158.c` | NVP6158C |
| `afe_nvp6114.c` | NVP6114 |
| `afe_nvp6124.c` | NVP6124, NVP6124B and NVP6114A |
| `afe_tp2823.c` | TP2823; TP2822 and TP2802C/D (the same vendor driver) |
| `afe_tp2825.c` | TP2825B, TP2850/TP9950, TP2860/TP9951 (one channel each) |
| `afe_tp_rk.c` | TP2855, TP2815 (MIPI only), TP9930: Rockchip's driver as the source |
| `afe_nvp19xx.c` | the 960H CVBS family's shared driver |
| `afe_nvp1914.c`, `afe_nvp1918.c` | NVP1914; NVP1918 and NVP1918C (variant data) |
| `afe_nvp6168.c`, `afe_nvp6188.c`, `afe_jaguar1.c` | NVP6168C and NVP6168; NVP6188 (and the MIPI link code it shares); Jaguar1 (NVP6324) |
| `afe_tvp5150.c` | TI TVP5150A/AM1 and TVP5151; its three short tables written in it as data, each line cited to Linux's driver (no generator: they are that driver's own register lists, 60 values) |
| `afe_tw286x.c`, `afe_tw286x_seq.c` | the Techwell chips (one driver, variant data); the set-ups **generated** by `scripts/afe/tw_vendor.py` |
| `afe_nvp6168_seq.c`, `afe_nvp6188_seq.c`, `afe_jaguar1_seq.c` | **generated** by `scripts/afe/nvp_vendor2.py` |
| `afe_nvp6134_seq.c`, `afe_nvp6158_seq.c`, `afe_nvp6114_seq.c`, `afe_nvp19xx_seq.c`, `afe_nvp6124_seq.c`, `afe_tp2823_seq.c`, `afe_tp2802_seq.c`, `afe_tp2825_seq.c`, `afe_tp_rk_seq.c` | **generated** from the vendor drivers (see [Tables](#tables)) |
| `afe_nvp_tables.c` | **generated** from the datasheets: the NVP6114 register-map defaults (its D1) |
| `afe_plan.h`, `afe_plan.c` | a mode's class on the chips: input format, multiplexing, the cameras' vote ([Plans](#plans-a-mode-on-the-chips-afe_planc)) |
| `tools/afe_demo/afe_demo.c` | command-line tool for a board |
| `tests/test_afe.c`, `tests/test_afe_techpoint.c` | host tests on a fake I2C bus (the second: the Techpoint chips but the TP2823) |
| `tests/test_afe_nextchip2.c` | the same for the newer Nextchip parts (256 banks: the MIPI ones use 0x20-0x23) |
| `tests/test_afe_techwell.c` | the Techwell chips' host tests, a fake bus of their own |
| `tests/test_afe_sofia.c` | the chips Xiongmai's Sofia tells apart (NVP6134 0x91, NVP1114/NVP1118), the ones reported and not driven, and the TVP5150 |

CMake builds `vigil_afe` (static library) and `afe_demo` on every platform:
plain C11 plus two Linux ioctls and `nanosleep`. hi3520dv200's vigild
links it (`VIGIL_PLATFORM_AFE`, [below](#wiring-it-into-hi3520dv200)).

## Interface

- **Bus.** An `afe_bus_t` is an `afe_i2c_ops_t` (register read and write at
  a 7-bit address, and an optional `sleep_ms` for the pauses the set-up
  sequences ask for; `NULL` sleeps for real) plus its context.
  `afe_i2c_open_gpioi2c()` is HiSilicon's bit-banged bus. Its ioctl takes
  the 8-bit address in bits 31:24, the register in 23:16 and the value in
  7:0 (OpenIPC/openhisilicon, `kernel/gpio_i2c`). It cannot detect a
  missing device: a read from one returns 0xFF. `afe_i2c_open_dev()` opens
  Linux i2c-dev and reads with one `I2C_RDWR` (repeated start). The drivers
  handle bank selection through register 0xFF (the TP2823's page
  register is 0x40). Each device caches the bank it last selected, so
  polling costs one read. `afe_i2c_open_hisi()` is i2c-dev on HiSilicon's
  own controller driver (`i2c-hisilicon.c` of the Hi3521A, Hi3531A and
  Hi3536 kernels), which looks at the first message of a transfer only,
  takes the 8-bit address (it writes `addr >> 1` to `I2C_TAR_REG`) and
  reads a register as one `I2C_M_RD` message carrying the register in
  its first byte, as the SDK's decoder drivers call it (`i2c_master_recv`
  with `buf[0] = reg`); `afe_i2c_open_dev()`'s two-message read would be
  taken there as a write of the register with a byte past the message.
  On hi3521a the decoders sit on that controller (`/dev/i2c-0`), unless
  the firmware found them only on two GPIOs it bit-banges and loaded the
  gpioi2c driver for them: then `/dev/gpioi2c` is there and is used
  (`hi3521a_pipe.c` `afe_bus()`). Xiongmai's AHB7004T-MH-V2 is such a
  board: its NVP6114A takes its clock on GPIO12_6 and its data on
  GPIO12_7, the I2C0 pads the other way round from the SoC's I2C_SDA and
  I2C_SCL, so the controller cannot reach it (its own gpioi2c.ko clocks
  bit 6 and shifts data on bit 7; qemu-bench with the stock application
  on that bus: "SampleChipType_V1 ... 6114A").
- **Finding chips.** `afe_probe(bus, devs, max)` scans 0x30–0x33 (pins
  SA1/SA0: `0 1 1 0 0 SA1 SA0`, the same figure in all six datasheets). It
  identifies each chip by DEV_ID at 0xF4 and REV_ID at 0xF5. It reads bank
  0 first (NVP6134C 0x90, NVP6158C 0xA0, NVP6124 0x84, NVP6124B 0x86, NVP6114A 0x85),
  then bank 1 (NVP1918 0x80, NVP1914 0x81, NVP1918C 0x82, NVP6114 0x83;
  0x80 counts four inputs, [Discrepancies](#discrepancies)). Then it
  scans Techpoint's 0x44–0x47 (8-bit 0x88–0x8E, the TP2823 driver's
  `tp2802_i2c_addr[]`): 0xFE = 0x28 is Techpoint, 0xFF the part (0x23:
  TP2823), 0xFD its revision. There it only reads (0xFF is the part
  number, not a bank select), and the Nextchip writes of the bank
  register never go to a Techpoint address. Each chip found becomes an
  `afe_dev_t`. An 8-channel board made of two 4-channel chips gives two
  devices. `afe_identify()` checks a single address; `afe_name()` gives the
  name with its revision.
- **Chips found, not driven.** A chip that answers with an ID no driver
  takes is kept by `afe_probe()` for `afe_probe_unknown()`, named where a
  source names the ID, so a board whose decoder is not driven says which
  it carries rather than showing no decoder: Techpoint parts by 0xFF/0xFD
  (TP2826/TP2827, TP2827C, or "Techpoint part 0x.. rev 0x.."), Nextchip
  ones by a DEV_ID with bit 7 set, as every Nextchip ID has (NVP6188C for
  bank 0 0xD2, else "Nextchip DEV_ID 0x.. (bank n)"; an address with no
  such ID holds something else and is not reported), and at a Techwell
  address the TW2815 by 0x59. The HiSilicon platforms log them: "analog
  decoder TP2827C at 0x8a: found, not driven by vigil".
- **What a chip can do.** `dev->caps` (`afe_caps_t`) gives:
  - inputs and ports;
  - `in_fmts`, the formats its inputs accept, and `partial_fmts`, those whose
    set-up no source gives completely;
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
  `mux`, `half`, `dual_edge` for an SoC that samples on both clock edges,
  `phase` (0: the vendor driver's choice; n: the clock selector's step
  n−1) and `delay` (−1: the vendor's). A port's clock follows the formats
  of its inputs, so set the inputs first. `afe_set_inputs()` writes the
  configured ports again afterwards, because the chips' mode tables
  overwrite them. If a port can no longer carry its inputs,
  `afe_set_inputs()` refuses (`AFE_ECOMBO`) and writes nothing.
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

Changed in this round, for the Mode feature that consumes `afe_fmt_info()`
and `afe_caps_t`: the format list grew (appended, the old values keep their
numbers), `afe_i2c_ops_t` gained `sleep_ms` at its end, and `phase` 0 now
means the vendor's phase.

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
| `ahd_8m7` (new) | 8MP | AHD 8M7.5 | 3840×2160 | 7.5 |
| `tvi_720p25` / `30` (new) | 720P | TVI 720P25 … | 1280×720 | 25/30 |
| `tvi_1080p25` / `30` (new) | 1080P | TVI 1080P25 … | 1920×1080 | 25/30 |
| `cvi_720p25` / `30` (new) | 720P | CVI 720P25 … | 1280×720 | 25/30 |
| `cvi_1080p25` / `30` (new) | 1080P | CVI 1080P25 … | 1920×1080 | 25/30 |
| `tvi_720p50` / `60` | 720P | TVI 720P50 … | 1280×720 | 50/60 |
| `tvi_3m18` | 3MP | TVI 3M18.75 | 2048×1536 | 18.75 |
| `tvi_4m15` | 4MP | TVI 4M15 | 2688×1520 | 15 |
| `tvi_5m12` | 5MP | TVI 5M12.5 | 2592×1944 | 12.5 |
| `tvi_4m25` / `30` | 4MP | TVI 4M25 … | 2560×1440 | 25/30 |
| `tvi_5m20` | 5MP | TVI 5M20 | 2592×1944 | 20 |
| `tvi_8m15` | 8MP | TVI 8M15 | 3840×2160 | 15 |
| `ahd_3m25` / `30` | 3MP | AHD 3M25 … | 2048×1536 | 25/30 |
| `ahd_4m25` / `30` | 4MP | AHD 4M25 … | 2560×1440 | 25/30 |
| `ahd_5m20` | 5MP | AHD 5M20 | 2592×1944 | 20 |
| `ahd_8m12` / `ahd_8m15` | 8MP | AHD 8M12.5, AHD 8M15 | 3840×2160 | 12.5/15 |
| `cvi_4m25` / `30` | 4MP | CVI 4M25 … | 2560×1440 | 25/30 |
| `cvi_5m20` | 5MP | CVI 5M20 | 2592×1944 | 20 |
| `cvi_8m12` / `cvi_8m15` | 8MP | CVI 8M12.5, CVI 8M15 | 3840×2160 | 12.5/15 |
| `ahd_1080p50` / `60` | 1080P | AHD 1080P50 … | 1920×1080 | 50/60 |
| `ahd_960p25` / `30` | 960P | AHD 960P25 … | 1280×960 | 25/30 |
| `cvbs_ntsc_960h_4x` / `cvbs_pal_960h_4x` | 960H | CVBS NTSC 960H, CVBS PAL 960H | 960×480i / 960×576i | 29.97/25 |
| `ahd_1080p12` / `ahd_1080p15` | 1080P | AHD 1080P12.5, AHD 1080P15 | 1920×1080 | 12.5/15 |
| `ahd_3mn18`, `ahd_4mn15`, `ahd_5mn12` | 3M-N, 4M-N, 5M-N | AHD 3M-N18 … | 1024×1536, 1280×1440, 1296×1944 | 18/15/12.5 |

The rows from `tvi_720p50` on came with the Techpoint
([Techpoint](#techpoint)) and the newer Nextchip chips
([Nextchip's newer parts](#nextchips-newer-parts-nvp6168-nvp6158-nvp6188-jaguar1)),
in two blocks appended to `afe_fmt_t`: the Techpoint one first (the AHD
3M25-8M15 ids, which both families take, are in it), then the Nextchip
one. Code, tables and tests name formats only by symbol or id string,
never by number.

The two `_4x` rows are CVBS sampled four times over (`ovs` 4 in
`afe_fmt_info_t`: 3840 bytes a line, 148.5 MB/s), the NVP6158/6168
driver's `AHD20_SD_H960_2EX_Btype`: the set-up its watchdog gives a CVBS
camera on a port of mixed slots, halved there to 1920 samples a line,
of which the capture keeps one in two (`afe_input_line`: the line's
samples and that drop; `afe_fmt_wide()` gives a plain format's
oversampled form). Detection never reports them: it reports the plain
960H, the same picture. Driven on the NVP6168C/NVP6168 only.

`ahd_1080p12` and `ahd_1080p15` are an AHD 1080P camera at half its rate
("NRT", the NVP6158/6168 driver's `AHD20_1080P_12_5P_EX` and `_15P_EX`):
half the lines a second, 74.25 MB/s, so a whole 1080P picture fits the
74.25 MHz slot of a 4-mux port at 297. A camera sends it after A-CP's
RT/NRT command (`afe_coax_rate`, [Plans](#plans-a-mode-on-the-chips-afe_planc)).
`ahd_3mn18`, `ahd_4mn15` and `ahd_5mn12` are, like 720N and 1080N, no
input formats: the half-width pictures of AHD 3M18, 4M15 and 5M12.5
(148.5 MB/s halved into a 74.25 MHz slot), the stock DVR firmwares'
"3M-N", "4M-N", "5M-N".

720N and 1080N are not input formats. They are the half-width pictures that
an X-format port (`half`) makes of AHD 720P and 1080P inputs
(NVP6134C/6158C only); TVI and CVI have no half-width entries yet. TVI 720P
is the "A" timing (the drivers' `EXT_720PA`, `TVI_HD`); the "B" timing
(`TVI_HD_B`) is left out. The capability masks (`afe_caps_t`'s
`in_fmts`, `partial_fmts`, `detect_fmts`, `AFE_FMT_BIT`) are 64 bits: the
format list outgrew 32 with the Techpoint and newer Nextchip chips. PAL-M, PAL-N, NTSC-4.43,
PAL-60, CIF and the Y/C-only port modes are left out.

**Wiring.** `afe_dev_t.wired` (with `nwired`) lists the chip's ports
the board sends to the SoC, in the capture unit's order, for
`afe_plan`; empty, ports 0, 1, ... An NVP6124 on the Hi3521A's
reference board sends on its ports 3 and 4 (the SDK's samples:
`portsel` 2 and 3), which hi3521a sets after the probe.

## Support matrix

✓ means set from a complete vendor-driver recipe. **P** means partial: no
source gives the whole set-up. – means the chip does not take that format.
Nothing here but the NVP6134C at AHD 720P25 has run on hardware with this
driver. The Techwell chips ([Techwell](#techwell-tw286x-tw296x)), the
Techpoint chips other than the TP2823 ([Techpoint](#techpoint)) and the
newer Nextchip chips
([Nextchip's newer parts](#nextchips-newer-parts-nvp6168-nvp6158-nvp6188-jaguar1))
have their matrices in their own sections.

| format | NVP6124 | NVP6124B | NVP6114A | TP2823 |
|---|---|---|---|---|
| CVBS NTSC/PAL D1 | ✓ (`VI_720H`) | ✓ | ✓ (the NVP6124's) | – |
| CVBS NTSC/PAL 960H | ✓ (`VI_SD`) | ✓ | ✓ (the NVP6124's) | ✓ (its SD, 960H as JUAN's code names it) |
| AHD 720P25/30, 720P50/60, 1080P25/30 | ✓ | ✓ | ✓ (the NVP6124's; two 1080P on a port, 297 MHz, not offered) | – |
| TVI 720P25/30 ("V1"), 1080P25/30 | – | – | – | ✓ |
| TVI 720P50/60 | – | – | – | ✓ |
| TVI 2.0 720P ("V2") | – | – | – | in the driver, not offered |
| 720N / 1080N output | ✓ (2MUX_HD_X, 2MUX_FHD_X, 4MUX_HD_X) | ✓ | ✓ (2MUX_HD_X, 2MUX_FHD_X) | – |
| one format per chip | one standard (NTSC or PAL) | no | one standard (NTSC or PAL) | no |
| inputs / ports | 4 / 4 | 4 / 2 | 4 / 2 | 4 / 2 (the driver sets 0xF6/0xF7 only) |
| mux per port | 1, 2, 4 | 1, 2, 4 | 1, 2 | 1, 2 |
| port clocks | 37.125, 74.25, 148.5; 297 (PLL 0x82 0x12) | the same | 37.125, 74.25, 148.5 | 148.5; 297 data on both edges (DDR_2CH) |
| detection | 0:0xD0+ch codes, 0xB8 loss | the same | the NVP6124's | 0x03 CVSTD, 0x01 loss/lock (per page) |
| picture | the NVP layout | the NVP layout | the NVP layout | 0x10-0x14 per page, no U/V gain |
| coax | not implemented | not implemented | not implemented | none (the driver sends what its caller gives) |


| format | NVP6114 | NVP6134C | NVP6158C | NVP1914 | NVP1918 | NVP1918C |
|---|---|---|---|---|---|---|
| CVBS NTSC/PAL D1 | P¹ | ✓ | ✓ | ✓ | ✓ | ✓ |
| CVBS NTSC/PAL 960H | ✓ | ✓ | ✓ | ✓ | ✓ | ✓ |
| AHD 720P25/30 | ✓ | ✓ | ✓ | – | – | – |
| AHD 720P50/60 | – | ✓ | ✓² | – | – | – |
| AHD 1080P25/30 | – | ✓ | ✓ | – | – | – |
| AHD 3M18/4M15/5M12.5 | – | ✓ | ✓ | – | – | – |
| AHD 8M7.5 | – | – | ✓ | – | – | – |
| TVI, CVI 720P/1080P 25/30 | – | ✓ | ✓ | – | – | – |
| 720N / 1080N output | – | ✓ | ✓ | – | – | – |
| one format per chip | yes | no | no | yes | yes | yes |
| inputs / ports | 4 / 2 | 4 / 2 | 4 / 2 | 4 / 4 | 8 / 4 | 8 / 2 |
| mux per port | 1, 2 (AHD); 1, 2, 4 (SD) | 1, 2, 4 | 1, 2, 4 | 1, 2, 4 | 1, 2, 4 | 1, 2, 4 |
| output clocks, MHz | 27/36, 54/72, 108/144 | 37.125, 74.25, 148.5, 297 (dual edge) | same as 6134C | 36, 72, 144 | 36, 72, 144 | 36, 72, 144 |
| detection | SD standard, 720P25/30 | classifier: SD, AHD, TVI, CVI up to 5M | VFC: everything it sets | NTSC/PAL | NTSC/PAL | NTSC/PAL |
| audio in (voice+mic) / out | 8+1 / 1 | 4+1 / 1 | 4+1 / 1 | 4+1 / 1 | 8+2 / 1 | 8+1 / 1 |

1. **NVP6114 D1.** No driver has a 720H recipe (HiSilicon's 108 MHz 720H
   code is commented out, wigewige's is never called). The driver resets the
   chip to the register map's defaults and sets VIDEO_FORMAT, AHD_DATA_EN,
   AHD_MD, HAR_MODE, STD_MODE_SEL and AUD_ENABLE as their descriptions say.
2. The NVP6158C datasheet's feature list has no 720P50/60; its driver has
   them (`AHD20_720P_50P/60P` with EQ entries).

**One format per chip.** The NVP1914, NVP1918, NVP1918C and NVP6114
drivers set whole-chip modes: one standard and one width (and on the
NVP6114, one AHD frame rate: AHD_MD is bank 3 0x5C for the chip). Only the
NVP6134C and NVP6158C set each channel on its own (EACH_REG_SET). Asking a
one-format chip for mixed formats returns `AFE_ECOMBO`. (The NVP6114's
driver can run 2×960H + 2×720P; vigil does not offer it.)

## Techwell (TW286x, TW296x)

Pre-HD CVBS decoders, every datasheet public on renesas.com (TW2864
FN7745, TW2865 FN7746, TW2866 FN7747, TW2868 FN7796, TW2960 FN7942,
TW2964 FN8288, TW2968). One driver, `afe_tw286x.c`, with a row per chip.

- **Addresses and identification.** 7-bit 0x28-0x2B (8-bit 0x50, 0x52,
  0x54, 0x56: HiSilicon's `TW2865A-D_I2C_ADDR`, GM's `iaddr`), probed
  after Nextchip's and Techpoint's. Only read: 0xFE [7:6] must be 0
  (DEV_ID[6:5]) and 0xFF [7:3] is DEV_ID, [2:0] REV_ID. No page is
  selected, so a TW2968 that another driver left on page 1 is not found
  (its page 1 has no ID; the TW2868's repeats 0xFF).

| chip | DEV_ID | inputs / ports | formats | page register | port registers | clocks | audio in / out |
|---|---|---|---|---|---|---|---|
| TW2864 | 0x06 (REV 0), 0x0C-0x0F (A-D) | 4 / 4 | NTSC/PAL D1 | none | CHMD 0xCA, MAINCH 0xCD, SELCH 0xCC | one: 27/54/108 | 4 / 1 |
| TW2865 | 0x18 | 4 / 4 | NTSC/PAL D1 | none | the same | one a port: 0xFA, 0x6A-0x6C | 4+1 / 1 |
| TW2866 | 0x19 | 4 / 4 | NTSC/PAL D1 (**P**: the TW2865's set-up) | none | the same | one a port | 4+1 / 1 |
| TW2868 | 0x1B (datasheet), 0x16 (JUAN's code: 0xFF = 0xB0) | 8 / 4 | NTSC/PAL D1 | 0x40, 2 pages | page 1 VDMD 0x60, slots 0x61-0x68 | one: 27/54/108 | 8+2 / 1 |
| TW2960 | 0x1C | 4 / 4 | NTSC/PAL 960H | none | CHMD | one: 36/72/144 | 4+1 / 1 |
| TW2964 | 0x1D | 4 / 4 | NTSC/PAL D1 and 960H | none | CHMD | one: 27-108 or 36-144 | 4+1 / 1 |
| TW2968 | 0x1E | 8 / 4 | NTSC/PAL D1 and 960H | 0x40, 3 pages | page 0 VDMD 0xE7, slots 0xE8-0xEF | one | 8+2 / 1 |

- **Set-up.** Every source sets the chip up whole for one standard and
  width (a module parameter): `one_format`. The tables are the SoC
  vendors' (above), generated by `scripts/afe/tw_vendor.py`; audio left
  out. HiSilicon's TW2865/TW2868 force the standard (SDT 0x0E+0x10n =
  0/1) and run the PLL for a 54 MHz XTI (0x60 = 0x05); the TW2960's and
  GM's for 27 MHz (0x15, or GM's 0x5B XTI) and the TW2960 leaves SDT on
  auto (7). The XTI is the board's: a board with the other crystal needs
  the other value. `afe_init` loads PAL (the HiSilicon modules' default
  `norm`) at the chip's width.
- **Ports** are written from the datasheets per port, over what the set-up
  left: 1, 2 or 4 inputs at 27/54/108 MHz (D1) or 36/72/144 (960H), the
  same values HiSilicon's 1D1/2D1/4D1 and GM's 1/2/4CH write (0xFA 0x40,
  0x45, 0x4A). CHMD's four-channel output is CH1-CH4 in order; VDMD's
  slots take any of the eight inputs. Two inputs may run on both edges at
  27/36 MHz (GM's 2-channel modes; CLKNO inverted, 0xFB [7]). The chips
  with one clock pair run every port at one clock (`AFE_ECOMBO`
  otherwise). `delay` is CLKNO/CLKPO_DEL (0x9F; 0x67-0x69 for ports 2-4 on
  the TW2865/TW2866); `phase` and half-width pictures are not offered.
  Cascade: the chips' cascade pins chain only audio (0x82, 0xCF in both
  SDKs); an 8- or 16-channel board is two to four chips, each its own
  `afe_dev_t`, each with its own ports.
- **Detection and loss.** VIDSTAT (0x00+0x10n, page n/4): [7] VDLOSS, [6]
  HLOCK and [3] VLOCK for `locked`. With SDT on auto, STDNOW [6:4] (0, 3
  NTSC; 1, 4-6 PAL, as HiSilicon's `TW2865_GET_VIDEO_NORM`; DETSTUS busy
  or SECAM: none). With a forced standard a locked input is at it, an
  unlocked one is guessed from DET50 (`guessed`). CVBS has no width: the
  chip's own.
- **Picture.** 0x01-0x06+0x10n in the input's page: brightness (signed),
  contrast, sharpness [3:0], saturation (SAT_U and SAT_V written alike,
  as both SDKs do), hue (signed, ±90°, not a circle). No separate U/V gain.
- **Audio** (every chip: 4 or 8 inputs, AIN5 mixing, a DAC, I2S/DSP
  record and playback, cascade) is out of scope.
- **Not run on hardware**, and no emulator models these chips: only
  `tests/test_afe_techwell.c` (101 checks, each value cited to a
  datasheet page or the vendor function) has run them.

## TI TVP5150 (TVP5150A, TVP5150AM1, TVP5151)

One CVBS (or S-Video) input to 8-bit BT.656, NTSC and PAL at 720 wide,
27 MHz: `afe_tvp5150.c`, from Linux's driver (`drivers/media/i2c/tvp5150.c`,
`tvp5150_reg.h`, GPL-2.0; its tables are TI's datasheet defaults). No TI
datasheet was at hand.

- **Addresses and identification.** 7-bit 0x5C and 0x5D (8-bit 0xB8/0xBA,
  the I2CSEL pin), probed after the other families, reads only: 0x80/0x81
  the device ID (0x51 0x50, or 0x51 0x51 the TVP5151), 0x82 the ROM's
  major version (3 the TVP5150A, 4 the TVP5150AM1, 1 the TVP5151;
  `tvp5150_detect_version`).
- **Set-up** as the driver's reset and stream-on for a BT.656 bus with no
  interrupt line: its default table, shared pins FID/VSYNC/GPCL/SCLK, the
  AM1's BT.656.4 timing (0x30 = 0), its enable table, input AIP1A, and the
  outputs YCbCr and clock on with the syncs embedded (MISC_CTL 0x6B). The
  standard is forced per format (0x28: 0x02 NTSC, 0x04 PAL) and stays on
  autoswitch before.
- **Ports.** One input, one port, 27 MHz, no multiplexing, delay or phase.
- **Detection and loss.** 0x88 bit 1 a signal; bits 1-3 (horizontal,
  vertical and colour lock) then 0x8C [3:0]: 0x01 NTSC, 0x03 PAL (PAL-M,
  PAL-Nc, NTSC 4.43 and SECAM have no format here).
- **Picture.** Brightness 0x09, contrast 0x0C, saturation 0x0A (0-255, 128
  the default), hue 0x0B (signed). VBI and S-Video are out of scope.
- **Verified**: `tests/test_afe_sofia.c` on a fake bus only.

## How each chip is set

- **NVP6134C** (from `nvp6134_drv.c`, `video.c`, `eq.c`):
  - `afe_init` is the module's load: EACH_REG_SET 0xF and both ports on
    (`nvp6134_system_init`: 0:0x80 0x0F, 1:0xCA 0x66), the A-CP's bank 3/4
    0x6B/0xEB cleared, then every channel set to "1080P no video" (PAL),
    the driver's idle mode.
  - Each channel then runs `nvp6134_set_chnmode`: `nvp6134_set_common_value`
    (banks 0, 5+ch, 9, 0x0A/0x0B), the format's `nvp6134_setchn_*` (banks 0,
    1, 2, 5+ch, 9, 0x11), `eq_init_each_format`, and the restart: bank 9
    0x40+ch 0x61, 35 ms, 0x60 (SD) or 0x00, then PD_VCHx 0. The A-CP (coax)
    set-up between them (`acp_each_setting`: bank 1 0xA8+ch/0xBC+ch MPP,
    5+ch 0x2F-0x32 and 0x7C/0x7D, bank 3/4) is left out of the format's
    set-up, as is audio: `afe_coax_init` writes it when the input's
    coax is first used ([Coax](#coax-the-cameras-controls)).
  - Formats: the driver's 720H (SD_MD 7/6) and 960H (1/0) for D1 and 960H;
    720P_2530 (AHD_MD 7/6), 720P_5060, 1080P_2530; 3M_NRT, 4M_NRT (QHD,
    2560×1440), 5M_NRT, which take its PAL path (its `nvp6134_mode`
    default); EXT_720PA/EXT_1080P (TVI) and EXC_720P/EXC_1080P (CVI).
    The 5M set-up leaves AHD_MD as it finds it; channels come to it from the
    no-video mode, so 0x81+ch 0x03 is written first.
  - Ports follow `nvp6134_set_portmode`: SEQ, CH_OUT_SEL, the clock (0x86
    1MUX_SD; 0x16 1MUX_HD, 2MUX_SD, 2MUX_HD_X; 0x56 2MUX_FHD; 0x46 the
    rest), CHID (bank 0 0x55/0x56: the slot in the port), "2mix cif"
    (1:0xE4/E5 0x10 for 2-mux SD or half width), "TM clock" (1:0xA0+port
    0x20 for 2MUX_SD, 4MUX_SD, 4MUX_HD_X).
  - **Not from the vendor driver, so not in the generated tables:** what
    the AHB7004T-MH-V2's stock firmware (Xiongmai's Sofia) writes for its
    8x1080N Mode and the driver has no mode for, taken from its register
    writes, run under emulation, and kept by hand in `afe_nvp6134.c` as
    register facts:
    - four half-width (1080N) inputs a port, 4MUX_MIX: the output clock
      at 297 MHz on one edge, `0xCD` 0x66 (the driver has 297 MHz only
      on both edges, its 4MUX_FHD); SEQ 1:0xC2/0xC3 0x10/0x32 with the
      half bits; 0xC8 bit 7; 0xE4/0xE5 0, 0xA1 0;
    - the port enables, 1:0xCA (VCLK_x_EN, VDO_x_EN: datasheet p78):
      only the ports the plan uses, every other off (0x22 for the first
      port alone), where the driver's init turns both on (0x66) and
      nothing turns one off.
    The generator (`scripts/afe/nvp_vendor.py`) reads the driver's source,
    which has none of these; regenerating the tables leaves them as they
    are. `tests/test_afe_sofia.c` and `test_afe.c` check them.
  - Detection: NOVID (0:0xA8), H_LOCK (0:0xE2), the classifier (bank 5+ch
    0xF0) through the datasheet's table (p88) and the driver's
    `nvp6134_vfmt_convert` for 3M/4M/5M/TVI/CVI. The driver's own
    detection also rewrites 0x81/0x85 and clocks while it hunts (AHD vs
    CVI); vigil does not.
- **NVP6158C** (from Rockchip's `nvp6158_drv`):
  - `afe_init` is `nvp6158_video_decoder_init`: EACH_REG_SET, the PLL reset
    (1:0x80 0x40, 0x61, 0x60, 30 ms apart), both ports on; per channel the
    common values, the "3M RT and up" picture set (banks 0x0A/0x0B 0x00-0x1F),
    auto detection (bank 0x13 0x30/0x31/0x32 bits, 0x40-0x4F), the no-video
    mode, the background colour (DATA_OUT_MODE 0xF), and
    `nvp6158_set_colorpattern`'s 0:0x78/0x79, set to 0x88 (black, as the
    other Nextchip inits have it) instead of the driver's 0xAA colour bars,
    so an input without a camera is a black tile under "No video".
  - Each format is `nvp6158_set_chnmode`: `set_chn_commonvalue` (0x54
    FLD_INV, 5+ch 0x69/0xB8, YC merge off), `onvideo_set` (5+ch 0x50 0xC6;
    an AFE power-down pulse for AHD/CVI 720P30), `new_format_set` (bank
    0x11, PN), the EQ table's 59 fields at distance 0 (base, coefficients,
    colour, timing, clocks 1:0x84/0x8C, scalers, 0x81/0x85 format codes,
    V_DELAY), its SD/HD rules, auto detection off, bank 0x11 cleared, the
    restart, the picture shown, and the colour pattern's 5+ch 0x2C/0x6A
    (0x6A 0x10, not the driver's 0x90: bit 7 draws a white box moving
    over an empty input's background).
    Coax (`nvp6158_coax_*_init`) is left out.
  - Ports: the shared code with this driver's clocks: 0x86 1MUX_SD, 0x16
    1MUX_HD and 2MUX_SD, 0x56 1MUX_FHD and 2MUX_FHD (297 dual edge), 0x58
    2MUX_HD, 2MUX_MIX and every 4-mux; TM clock 0x20 for 2MUX_SD/HD/MIX
    and 4MUX_SD; no 1:0xE4/E5. Rockchip's own start code writes 0:0x54 0x00
    (no channel IDs) and puts ch1+ch2 on both ports in 2-mux; vigil does
    not copy that.
  - Detection: NOVID, H_LOCK, and the VFC (bank 0x13 0xF0+ch in auto mode,
    bank 5+ch 0xF0 once a format is set, as the driver's debounce reads it)
    through `nvp6158_arrVfcType`. CVI and AHD 1080P25 share 0x36: bank 0x13
    0xAB after 0x13:0x2B = ch, AHD at ≤ 0x09 (the driver takes ten samples
    100 ms apart, vigil three). The driver's other second stages (5M20
    AHD/TVI/CVI, 8M CVI/TVI, 1080P NRT) are for formats vigil does not set.
- **NVP6114** (HiSilicon `nvp6114_ex`): `nvp6114_720p_30fps()` or
  `_25fps()` (banks 0-5, registers 0x00-0xFD each, then the PLL at
  0x03/0x10 and two soft resets, 100 ms pauses), then
  `nvp6114_960H_setting(std, 0)` for AHD or `(std, 0x0F)` for 960H. Ports:
  the datasheet's registers (VPORT 0xC0-0xC3, CH_OUT_SEL in 0xC8, VCLK
  0xCC/0xCD) with the driver's clocks (0x66 for two AHD at 144 MHz, 0x46 for
  two 960H at 72). No source has 4-mux AHD or 1-mux. Detection (SD_DET,
  30P_DET, 25P_DET, AUTO_NT, p85-p86) is the datasheet's; the driver
  checks SD first and bank 1 0xF0.
- **NVP6124** (Hi3521A SDK `nvp6124`, "sdk"):
  - `afe_init` is the module's load: `nvp6124_pal_common_init()` (banks
    0-4 and 9-B whole, then `nvp6124_system_init()`: PLL 1:0x82 0x14, its
    reset with 100 and 10 ms pauses), PAL being the module's default
    `nvp6124_mode`. Its port writes (1-mux channel order, 0xCA 0xFF) are
    left to `afe_set_port`.
  - The driver sets one standard for the chip: a format of the other
    family writes the other common tables first (as its ioctls do when
    `nvp6124_mode` changes), and NTSC and PAL together are `AFE_ECOMBO`.
  - Each channel: 0:0x80 0x0F and 1:0x93 0x80, then
    `nvp6124_each_mode_setting()`'s case for `VI_720H` (D1), `VI_SD`
    (960H), `VI_720P_2530`, `VI_720P_5060`, `VI_1080P_2530`: bank 0
    per-channel values, 1:0x88/0x8C+ch, 1:0xD7 bit ch, the bank 5+ch table
    (`NVP6124_B5678_*`) and its edits, bank 9 0x40+ch, 0x44 bit ch and the
    PN values; and bank 2 0x16+ch/2's nibble (0 SD, 5 HD), written by
    `afe_nvp6124.c` because its step is ch/2. Its 1:0xCC+port clock write
    is the port's. The coax set-up after it (`init_acp`,
    `acp_each_setting`) is left out.
  - Ports (`nvp6124_set_portmode`): 0:0x56 (0x10, 0x32 for 4-mux),
    1:0xC0+2p/0xC1+2p the slots, 1:0xC8+p/2's nibble (0; 2, 1 for X; 8, 3
    for X), 1:0xCA bits p and p+4, 1:0xCC+p 0x36 (37.125), 0x46 (74.25),
    0x66 (148.5). 2MUX_FHD (two 1080P) and 4MUX_HD switch the PLL to its
    297 MHz mode (0x82 0x12, `nvp6124_set_clockmode`), every other mode
    back; 2MUX_FHD runs 0x46 on both edges and sets its channels'
    1:0x88+ch 0x88, 0x8C+ch 0x42.
  - Detection: 0:0xB8 [3:0] no video; 0:0xD0+ch the format code (the
    codes of the ioctl's disabled auto-mode block: 0x01/0x02 NTSC/PAL SD,
    0x04/0x08 720P30/25, 0x10/0x20 720P60/50, 0x40/0x80 1080P30/25). The
    driver's `video_fmt_det()` also rewrites 0x21/0x23+4ch and 5+ch 0x47
    as it reads; vigil does not. No lock register: `locked` is "a code".
- **NVP6114A** (Xiongmai's `Sofia`, "xm", and the SDK's
  `nvp6114a_set_portmode`): the NVP6124 above, both drivers agree, for
  everything but the ports. Two ports, p 0-1 (`nvp6114a_set_portmode`):
  0:0x56 0x10; 1:0xC2+2p and 0xC3+2p the slots ((ch << 4 | ch) for one
  input, the pair for two), 1:0xC6/0xC7 = 1:0xC4/0xC5 read back; 1:0xC8+p
  the whole byte (0x00 one input, 0x22 two, 0x11 two half-width); the
  clock at 1:0xCD+2p (0x36 37.125 MHz, 0x46 74.25, 0x66 148.5); 1:0xCA
  0xFF, xm's per-channel set-up's (`sub_3265BC`, 0x32a158). xm picks the
  mode from the recorder's (its init, 0x32ab64: SD 2MUX_SD, 720P
  2MUX_HD, "720P-X" 2MUX_HD_X, 1080N 2MUX_FHD_X), both ports in it, two
  inputs each. Where the two drivers differ, vigil follows xm: 2MUX_HD_X
  clocked at 0x46 (the SDK's 0x66), and the pair a port carries is the
  plan's (the SDK puts the 0x10 pair on chid 0; xm swaps it in three
  modes). Their 4-mux and 297 MHz (2MUX_FHD) cases disagree (xm writes
  0:0x55 where the SDK writes 0x56, other CH_OUT_SEL values) and its
  board never uses them: not offered.
- **NVP6124B** (Rockchip's `nvp6124b.c`, "rk"): one common table set for
  both standards (`nvp6124b_common_init`: PLL 0x82 0x12, a 1 s pause
  after its reset; its I2C self-test writes 0:0x0D 0x08 first), so
  standards mix per channel (0:0x54 bit 4+ch, `nvp6124_set_fpc`). The
  channel set-up is the same function's `chip_id == NVP6124B_R0_ID`
  branches (other 0x30, 0x58, 0xA0, 1:0x88/0x8C values, 9:0x44 written
  0, no B5678 table for SD), `nvp6124b_syncchange()`, and bank 9
  0x64-0x6B. Two ports (`nvp6124b_set_portmode`): 1:0x90+p/0x92+p and
  0xA0+ch the mode (3, 1, 2 or 0), 1:0xC0+2p the slots (+8 for 720N),
  1:0xC8's nibble p, the clock at 1:0xCF-2p (0x86, 0x16 or 0x1A, 0x43),
  1:0xCA 0xAE. Its 1MUX_SD also clears 1:0xC8+p whole (the other port's
  nibble with port 0's): not copied.
- **TP2823** (Hi3521A SDK `tp2823`): registers below 0x40 are a channel's,
  behind the page register 0x40 (0-3, 4 all); 0x40 and up the chip's.
  - `afe_init` is the module's load for its `output` parameter (MUX_1CH,
    its default): `tp2802_comm_init()` (0x02 header, common values,
    `TP282x_output()`, channel IDs 0x34, both PTZ banks' lines, TX/RX on;
    its audio left out), 720P25 on all channels, the PLL (0x44 bit 6, 10
    ms), ADC (0x3B) and soft (0x06 bit 7) resets.
  - A format is what its watchdog writes once it finds one: TVI
    `tp2802_set_video_mode()` (the raster at 0x15-0x1D, 0x02 [2:0]),
    `tp282x_SYSCLK_V1()`, `TP2823_V1_DataSet()`; CVBS
    `TP2823_{PAL,NTSC}_DataSet()` (and its channel-3 0x0D), 
    `tp282x_SYSCLK_V2()`. These differ with `output`, so there is a
    sequence per output mode and channel.
  - Ports: one input a port is MUX_1CH, two up to 148.5 MHz MUX_2CH, two
    1080P on both edges DDR_2CH (0x45 0x54, 0xF4 0x60, 0xF6 |0x08).
    `output` is the chip's: a port in another mode than its configured
    sibling is `AFE_ECOMBO`, and a change loads the driver's set-up for
    the new mode (as a module reload with the parameter would) and sets
    every input's format again. The slots: 0xF6 (port 1), 0xF7 (port 2), a
    nibble each. No phase or delay is in the driver.
  - Detection: per page, 0x01 bit 7 (or, with 0x2F = 0x08, 0x04 ≥ 0x30)
    no video, 0x01 & 0x68 = 0x68 locked, 0x03 [3:0] the format. SD gives
    no standard (the watchdog tries PAL and NTSC in turn until the channel
    locks): the input's own when it locks at it, PAL `guessed` otherwise.
  - Picture: `TP2802_SET_IMAGE_ADJUST` writes 0x10-0x14 in the channel's
    page with the caller's values and no scale; brightness is taken as
    signed (an assumption), sharpness is [4:0].
- **NVP1914/1918/1918C** (GM8136 SDK): the standard's common tables (banks
  0-3, 0-4 on the 1918C), the width's mode writes (720H is "SH720", 720
  pixels at 36 MHz per channel), the NVP1914 R2 fix (DEV_ID 0x81 is the
  R2) or the NVP1918C colour adjust, and the PLL at 144 MHz, latched
  (1:0x48 0x60/0x61/0x60, 0x5E, 0x38, soft reset; 100 and 10 ms pauses).
  Ports: VPORT 0xC0-0xC7, CH_OUT_SEL nibbles, VDO enables, VCLK
  0xCC-0xCF with the drivers' 0x70 for 4-channel 144 MHz. Every driver
  runs 4-mux only; 1- and 2-mux come from the datasheets alone. Detection
  reads NOVID (0xD8), H_LOCK (0xEE) and Auto_NT (0xEF/0xF0); the drivers
  read NOVID only.

## The NVP6134C 720P25/30 mode code

Table 2.1 (p12) gives AHD_MD 7/6 for 720P25/30; Table 7.1 (p87) gives B/A
(the "EX" modes) with 37.125 MHz sampling. The vendor driver that ran the
board writes **7/6** (`nvp6134_setchn_ahd_720p`: 0:0x81+ch 0x07 PAL / 0x06
NTSC, 1:0x84+ch 0x00, 1:0x8C+ch 0x0A, FSC 0x45 0x08 0x10 0x4F as Table
7.2) and never uses B/A, so vigil writes 7/6. Rockchip's NVP6158 driver
has the same codes (`AHD20_720P_25P/30P`: format_set1 0x07/0x06); there
0x0A/0x0B are CVI/TVI 720P EX.

The board's state under the vendor module is reproduced: the module's load
leaves bank 5+ch 0x5C, 0x77-0x79 and 0xD4 set by the no-video mode, which
its 720P25 set-up does not rewrite; vigil's init runs the same no-video
mode (`nvp_vendor.py board` lists those registers).

## Discrepancies

The datasheet against the vendor driver, where it matters (vendor wins):

- **NVP6134C**: 720P25/30 mode code (above); 1080P30 FSC 0x2C **0xAF**
  0xCA 0x52 (Table 7.2: 0xF0); 3M/4M/5M set-ups exist only in the driver
  (5M: SPL_MD 5, where Table 2.1 says 4); SD output width: the driver's
  720H and 960H modes (SD_MD 7/6 and 1/0), not Table 7.1's SD_2EX C/D.
  Table 2.6 (p22) swaps the CH_OUT_SEL nibbles; the map, the detail and the
  driver agree with each other.
- **NVP6158C**: the old driver wrote NVP6134C codes the datasheet never
  confirmed; most were wrong (0x0A/0x0B are CVI/TVI 720P EX here, 0xC0/0xD0
  no SD mode). Within the vendor data: TVI_HD_25P's 1:0x8C is 0x04 where
  TVI_HD_30P's is 0x44 (Rockchip's EQ table; followed as is).
- **NVP6114**: the datasheet's 30P/25P columns (04.03.2014) are older than
  the SDK's tables ("140621 ver 0.1"): about 120 registers apart, mostly
  tuning, and the pair-mode registers (1:0x45/0x47/0x50, bank 3 0xE0-0xFF).
  VCLK delay 6 in the driver, 0 in the datasheet.
- **NVP1918**: its recommended tables leave the PLL at 108 MHz (1:0x4A/0x4B
  0x22/0x20), with which no 36 MHz-per-channel port runs; every driver sets
  0x03/0x10 (144) and latches it. Its 960H mode also needs bank 3 0x80
  0x40, 0x81-0x8F 0x08 for all eight channels, 0x62 0x01, 0x68/0x69 0x55
  and bank 2 0x12 0xFF, which the tables leave out. The +0x80 mirror for
  channels 5-8 is confirmed; bank 3 0x89-0x8F (channels 5-8) was missing.
  Delays are tuned (NTSC 960H Y 0x12/H 0x9C, PAL 960H 0x11/0xB8, NTSC
  SH720 0x12/0x96, PAL SH720 0x11/0xA7).
- **NVP1918C**: the PDF conversion spaced out the bank 1 0x40 grid row
  ("0 x 4 0"), so 1:0x46-0x4F (the PLL among them) were dropped, and the
  NTSC bank 4 grid (8.1.5, p107) repeats row 0x70 as 0x80; `nvp_tables.py`
  now reads both right (the register map and both drivers agree). The
  drivers keep 0:0x18/0x19 at 0x88 in SH720 where 8.4 has 0x44.
- **NVP1914**: the R2's H_DELAY must be odd ("VALUE NEEDS TO BE ODD"): 0x6D
  NTSC, 0x7F PAL in 720H where 9.4/9.5 have 0x6E/0x80.
- **NVP6124B**: Rockchip's bank tables are the SDK's NVP6124 30P ones
  but for 1:0x93 (0x80; also written by the SDK's mode set-up), bank 0
  0x80, bank 4 0xFF and twelve bank 2 values (0x00-0x0E even, the motion
  block: 0x10 where the SDK has 0x03). Nexell's `nvp6124B_reg.h` has
  other tables again (its 30P set: 105 to 117 registers apart in banks
  0-2); vigil follows Rockchip's, a driver written for the B part alone,
  whose code also branches on it. Neither has run here.
- **IDs**: an NVP1914 R0/R1 reports 0x80, the NVP1918's ID, with the
  NVP1918's REV_IDs too (Hi3521 SDK `nvp1918.h`: `NVP1914_R0` =
  `NVP1918_R0` = 0x8000, `NVP1914_R1` = `NVP1918_R1` = 0x8080; its driver
  sets both up alike), and no register either datasheet lists tells them
  apart (the R2 datasheet's reserved bank 0 0x88-0x8A describe the R2, not
  the earlier parts). So `afe_identify()` counts four inputs for 0x80
  ("NVP1918/NVP1914"), the ones both have, and a board known to carry an
  NVP1918 gets all eight with `afe_full_inputs()`. REV_ID bit 6 marks
  the 720H-only "B" parts, the NVP1118B (at 0x80) and the NVP1114B (at
  0x81): Xiongmai's Sofia names them so by REV_ID (AHB7008T-MH-V2
  V4.03.R11, `PrintFvideoType`: 0x80 REV 0x40/0xC0 "NVP1118/4", 0x81 REV
  0x40 "NVP1114_R2") and drives them as the NVP1918/NVP1914; HiSilicon's
  Hi3521 SDK driver built for them (`-DNVP1118B`) sets the 720H mode only.
  vigil names them by the bit and offers D1 only (`rev_caps`). That SDK
  build also clocks 720H at 108 MHz (`VDEC_108M`) where vigil's SH720
  runs at 144 MHz, as for the NVP1918: not ported, not run.
- **NVP6134 / 6134B / 6134C**: the vendor driver (`common.h`) has
  DEV_ID 0x91 for the first NVP6134 (`NVP6134_R0_ID`) and 0x90 for both
  the NVP6134B and the NVP6134C, told apart by REV_ID (bank 0 0xF5):
  0x00 the B, 0x01 the C (the C's datasheet: DEV_ID 0x90, REV_ID 0x01,
  p39). The board reads 0x90 / 0x01: an NVP6134C, as its marking says.
  The 0x91 NVP6134 is driven as these are (`afe_nvp6134_91`): the
  vendor's video set-up has no test of the ID (only `audio.c` writes the
  NVP6134C's audio cascade otherwise, which vigil does not set), and
  Xiongmai's Sofia (AHB7004T-MH-V2 V4.03.R11, `SampleChipType_V1`,
  `fvideo_register`) names 0x91 "6134" and gives it the 6134B's
  operations. Not run on a 0x91 chip.
- **True D1**: JUAN's code runs the NVP19xx's 720H at a 108 MHz PLL (27 MHz
  per channel); the GM and HiSilicon drivers run SH720 at 144 MHz, as vigil
  does.

## Coax: the cameras' controls

A DVR's camera can be driven up its own coax cable ("UTC", up the coax):
the decoder chip puts a command into the vertical blanking of the line it
receives the camera on, through its MPP1-4 pins ("Coaxial Output", p14),
and the camera opens its OSD menu, moves through it, or moves its lens.
`afe_coax_init(dev, input, protocol)` sets an input's transmitter up,
`afe_coax_send(dev, input, cmd)` sends one command (set up first when
not), `afe_coax_cmds()` says what the input takes. The commands are
vendor-neutral (`afe_coax_cmd_t`): stop, menu, menu close, up, down,
left, right, enter (Set), zoom, focus and iris both ways, preset 1-3.

**NVP6134C** (`afe_nvp6134_coax.c`), from the vendor driver that ran the
board (openhisilicon `kernel/nvp6134c`: `acp.c` `acp_each_setting()`,
`acp_set_baudrate()`; `coax.c` `nvp6134_coax_command()`,
`nvp6134_presend_comm()`, `nvp6134_send_comm()`, their byte tables) and
the datasheet (4.1-4.2 p33-p35, the bank 3/4 map p47-p50, Table 7.4
p88). Registers: bank 3 for channels 1-2, bank 4 for 3-4, +0x80 for the
second of each pair.

| protocol | formats | data | shot | commands | source |
|---|---|---|---|---|---|
| `pelco` (Coaxitron) | CVBS | 4 bytes at PELCO_TXDAT 0x20, mode 0x06 | PELCO_CTEN 0x0C, 30 ms | all but close; presets | vendor's last table |
| `acp16` (16-bit Pelco) | AHD 720P25/30 (default) | 4 bytes at 0x20, mode 0x06 | 0x0C, 70 ms | all but close; presets | vendor's `AHD_PELCO_16BIT` (defined in its `common.h`) |
| `acp8` (8-bit A-CP, Pelco-D bytes) | AHD 720P, 1080P25/30, 3M18 | 4 bytes at TX_DATA 0x10, mode 0x10 | 0x09 = 0x08, 25 ms (3M: 55) | all but close, presets | vendor's `#else` branch; Table 7.4 for 720P |
| `tvi` | TVI 720P/1080P | 10 bytes at 0x10, mode 0x08 | 0x09, 25 ms | all but close, presets | vendor `EXT_CMD_*` |
| `cvi` | CVI 720P/1080P | 14 bytes (12, a pre-shot, 2), mode 0x40 | 0x09, 25 ms | all (with close) but presets | vendor `EXC_CMD_*` |

Each command: PACKET_MODE (0x0B) for the protocol, 20 ms, the data
cleared and shot once (not TVI), the command, the shot, reset (0x10),
and 0x0B back to 0x10 (A-CP, the receiver's mode), as the vendor does.
The set-up: bank 1 0xA8+ch / 0xBC+ch (the MPP pins as coax outputs:
past the datasheet's map), bank 5+ch 0x2F-0x32, 0x7C/0x7D, the
transmitter per format (baud, start line, active lines, byte length,
BL_HSP), the receiver (header 0x55, its start line and size), and a
clear of its buffer (10 ms, then 200 ms). Not done: AHD 720P50/60 (the
vendor writes the Pelco registers and shoots the A-CP transmitter), 4M
and 5M (it sends eight bytes out of a four-byte table), the vendor's scan
and pattern commands, the TVI "OSD enter" of Rockchip's newer NVP6158
driver (the NVP6134C driver's Set is 0x0F, its OSD too). CVI's menu
moves are the vendor's "fulhan CFHD UTC osd" codes, which its ioctl sends
for CVI 1080P only; vigil sends them for 720P too. 1080P30's BL_HSP is
the vendor's 0xBB, Table 7.4 has 0x248.

Other chips: none yet. The NVP6124's driver has coax too
(`coax_protocol.c`: `init_acp()` with 1:0xBD-0xBF, `acp_each_setting()`,
`nvp6124_pelco_coax_mode()`, `nvp6124_pelco_command()` with SD, 720P
and 1080P byte tables in the same bank 3/4 layout); it is not ported in
this round. The TP2823's driver only carries what its caller gives
(`TP2802_SET_PTZ_DATA`: eight bytes in two lines at 0x56+10ch,
0xBB to send), with no command table: nothing to port. The NVP6158C's datasheet describes the same coax
for AHD, TVI and CVI and Rockchip's driver has it
(`nvp6158_coax_protocol.c`, `nvp6158_coax_table.h`: the same command
bytes, other line timings, MPP select 0x08+ch); not implemented.

**On the board** (2026-12-02, the Xiongmai NVP6134C board, one AHD
720P25 camera on input 1): vigil's set-up and commands go out (the
chip's registers read back as written) and the camera's own A-CP
status comes in on the receiver (bank 3 0x50-0x57: `55 a3 ..`, changing),
but the camera showed no OSD menu for `menu`, `enter` (also eight in a
row), `down`, preset 95 set or called, in `acp16` and `acp8`, nor for
the vendor's own module (`nvp6134_ex`, `IOC_VDEC_SET_CHNMODE` 720P then
`IOC_VDEC_PTZ_PELCO_SET`/`UP`/`IRIS_OPEN`/`ZOOM_TELE`), nor for MPP
select values 0x00-0x0F on the other pins. Whether the board drives its
MPP pins onto the inputs (the transmit side needs a coupling circuit
the receive side does not) or the camera wants other commands is not
known yet. Unverified: every protocol's effect on a camera.

## Picture

`afe_pic_set(dev, input, which, value)` and `afe_pic_get`: brightness,
contrast, saturation, hue, sharpness, U and V gain per input, 0..100
with 50 the value the format's set-up wrote (read back from the chip
right after it). Every NVP datasheet's bank 0 map has them at the same
place: 0x0C, 0x10, 0x14 ([7:4], H_SHARPNESS; V_SHARPNESS [3:0] is kept),
0x3C, 0x40, 0x44, 0x48 + input, +0x80 for inputs 5-8 (NVP6134C p37-p39,
details p52-p55), so all six chips have them. A vigil step is two
register units (brightness: signed, -128..127; contrast, saturation, U/V
gain: x0..x2 over 0..255), one for hue (1.4 deg, wrapping), a sharpness
step per six. The NVP1914 keeps hue and U/V in [7:2]: four units a step.
The vendor driver's `nvp6134_video_set_*` work the same way (the
format's table value plus an offset). A value set before an input has a
format is kept and written with its set-up; `afe_set_inputs` writes them
again after any set-up (which rewrites the registers). No black-level
register is in any of the maps. On the board: brightness and saturation
of input 1 changed the RTSP picture as expected and back (the "Verified"
list below).

## Verified

- **On hardware, through the vendor's driver only:** a Xiongmai
  Hi3520DV200 DVR with an NVP6134 at 8-bit address 0x60, DEV_ID 0x90, ran
  AHD 720P25 over BT.656 2-mux 720P (OpenIPC/vigil#29). The vendor's
  `open_nvp6134_ex` module set it up. NOVID (bank 0 0xA8) changed from
  0x0F to 0x0E when a camera was plugged into input 1. `test_afe` uses
  those values for its detection checks.
- **vigil's NVP6134C driver, on the same board** (2026-12-02, without the
  vendor's module): AHD 720P25 on all four inputs, 2-mux 720P ports; the
  camera on input 1 correct on HDMI, over RTSP (main and sub-stream) and
  in the JPEG snapshot. Its registers, banks 0, 1, 2, 5-0xB and 0x11 read
  under the vendor's module and under vigil (`afe_demo dump`, the
  board-test kit's `vendor` and `vigil` steps), differ in 14 registers,
  each of which also changes by itself within 5 s under one driver or
  the other: status, not set-up. They are bank 0 0xC0-0xC3 and 0xF2
  (not in the datasheet's map, written by neither driver), bank 2 0x1C
  (past the four channels' motion registers 0x00-0x1B, written by
  neither), and in input 1's bank 5 0xC5, 0xC7, 0xE0, 0xE3, 0xE8, 0xE9,
  0xEB and 0xF2: the vendor's `eq_common.c` and `video.c` only read
  0xC4/0xC5 (sync width), 0xE2/0xE3 (ACC gain), 0xE8/0xE9 and 0xEA/0xEB
  (the Y slopes) and 0xF0/0xF2 (the format detector). 0xEE/0xEF of the
  inputs without a camera (banks 6-8) read 0x02xx in one vendor run and
  0x0000 in the next. No set-up register differs.
- **Reading the registers under a running vigild:** `afe_demo` selects
  banks too, and vigild remembers the bank it last selected (its status
  reads do not select it again). A dump taken while vigild ran read part
  of bank 7 from bank 0 (vigild had selected it meanwhile), and vigild's
  next loss reads came from whichever bank `afe_demo` left: inputs
  without a camera flapped between "signal" and "no signal". The kit now
  pauses vigild (SIGSTOP) for each dump, and `afe_demo` puts back the
  bank it found selected on every chip when it exits.
- **Coax and picture, on the same board** (2026-12-02): picture
  adjustments through vigild's API changed input 1's picture over RTSP
  (brightness 80/saturation 10 washed out, 30/90 with contrast 70 darker
  and stronger, applied at vigild's start from the file too) and back at
  50. Coax commands go out as the vendor's do; the camera did not react,
  to vigil's nor to the vendor module's ([Coax](#coax-the-cameras-controls)).
- **Checked on the host:** `tests/test_afe.c` (415 checks, coax and
  picture among them): every check
  cites the datasheet page or the vendor function its expected value
  comes from; `tests/test_afe_techpoint.c` likewise for the Techpoint
  chips (each check names the vendor function). `afe_demo` cross-compiles with the OpenIPC musl ARM
  toolchain.
- **Unverified everywhere:** every Techpoint chip ([Techpoint](#techpoint)); every NVP6124, NVP6124B, NVP6114A, NVP6158C,
  NVP6158, NVP6168(C), NVP6188, Jaguar1, NVP6114 and NVP19xx path; every
  Techwell chip (TW2864, TW2865, TW2866, TW2868, TW2960, TW2964, TW2968),
  including the TW2868 ID 0x16 that only JUAN's code has;
  the NVP6134C's formats other than AHD 720P25; detection of anything but
  "no video" and 720P25; the clock phases outside the vendors' modes (1-
  and 2-mux on the NVP19xx come from the datasheets alone).

## Tables

`scripts/afe/nvp_vendor.py` reads the vendor drivers' C source as text (it
never compiles or runs it) and evaluates their set-up functions:
straight-line register writes, with `Exec` their loops, switches and
whole-bank arrays, following calls between them; with `Exec2` (NVP6124,
NVP6124B, TP2823) also their register reads, a value read, changed and
written back being a read-modify-write fact, and their array lookups. It writes the facts
(bank, register, value, order, pauses) as `nvp_chop_t` tables: per channel
(NVP6134C, NVP6158C) in a channel-relative form (`bank+ch`, `bank+ch/2`,
`reg+n·ch`, `reg+0x80·(ch&1)`, bit `ch` or `ch+4` set or cleared,
even/odd-channel values, pauses), whole-chip otherwise.

```sh
python3 scripts/afe/nvp_vendor.py <openhisilicon>/kernel/nvp6134c c > src/platform/afe/afe_nvp6134_seq.c
python3 scripts/afe/nvp_vendor.py <rockchip kernel>/drivers/media/i2c/nvp6158_drv c6158 > src/platform/afe/afe_nvp6158_seq.c
python3 scripts/afe/nvp_vendor.py <hi3520dv200 mpp>/mpp/extdrv/nvp6114 c6114 > src/platform/afe/afe_nvp6114_seq.c
python3 scripts/afe/nvp_vendor.py <gm8136 sdk>/Software/Embedded_Linux/source/module_2015-01-09/front_end/decoder/nextchip c19xx > src/platform/afe/afe_nvp19xx_seq.c
python3 scripts/afe/nvp_vendor.py <openhisilicon>/kernel/nvp6124/hi3521a c6124 <firefly kernel>/drivers/media/platform/rk-cif/nvp6124 > src/platform/afe/afe_nvp6124_seq.c
python3 scripts/afe/nvp_vendor.py <openhisilicon>/kernel/tp2823/hi3521a ctp2823 > src/platform/afe/afe_tp2823_seq.c
python3 scripts/afe/nvp_vendor.py <openhisilicon>/kernel/nvp6134c board   # what the no-video load leaves
python3 scripts/afe/tp_vendor.py <openhisilicon>/kernel/tp2823/hi3521a c2802 > src/platform/afe/afe_tp2802_seq.c
python3 scripts/afe/tp_vendor.py <luban>/source/linux-5.10/drivers/media/i2c/tp2825b <luban>/source/linux-5.10/include/uapi/video c2825 > src/platform/afe/afe_tp2825_seq.c
python3 scripts/afe/tp_vendor.py <rockchip kernel>/drivers/media/i2c/techpoint crk > src/platform/afe/afe_tp_rk_seq.c
python3 scripts/afe/nvp_vendor2.py <rockchip kernel>/drivers/media/i2c c6168 > src/platform/afe/afe_nvp6168_seq.c
python3 scripts/afe/nvp_vendor2.py <rockchip kernel>/drivers/media/i2c c6188 > src/platform/afe/afe_nvp6188_seq.c
python3 scripts/afe/nvp_vendor2.py <rockchip kernel>/drivers/media/i2c cjaguar1 [--misses] > src/platform/afe/afe_jaguar1_seq.c
python3 scripts/afe/tw_vendor.py <Hi3515-SDK>/extdrv/tw2864 <openhisilicon>/kernel \
    <gm8136 sdk>/Software/Embedded_Linux/source/module_2015-01-09/front_end/decoder/intersil \
    > src/platform/afe/afe_tw286x_seq.c
```

`scripts/afe/tp_vendor.py` uses `nvp_vendor.py`'s `Exec2` for the
Techpoint drivers ([Techpoint](#techpoint)) and writes `afe_seq_t`
tables (page, register, value or bits, pauses); Rockchip's straight-line
`techpoint_write_reg()` calls and `{ reg, val }` tables it reads with a
pattern.

`nvp_vendor2.py` uses the same readers on the newer drivers (an `Exec3`
that also takes a read OR'ed into a plain value, reads through a pointer,
the drivers' structs flattened to the channel and format in scope, the
Jaguar1's `REG_SET_*` macros expanded, its tables' fields looked up by
pointer). Where a driver writes a register field the channel-relative
ops cannot say (the Jaguar1's `vd_register_set` with a bit position and
size), the tables are `nvp_chopm_t`: the same op with a mask.

`scripts/afe/tw_vendor.py` (the Techwell chips) evaluates the same way:
straight-line writes, `for` loops, `if`/`else` on the standard, table
writes and calls; writes to 0x40 on the 8-input chips become the page of
what follows, and audio functions and registers are left out.

`scripts/afe/nvp_tables.py` reads the datasheets converted to Markdown
(`<!-- page N -->` markers): the "Recommended Register Setting" grids and
the register maps. It generates `afe_nvp_tables.c` (the NVP6114 defaults
its D1 path writes) and prints every table (`tables`) for comparing the
vendors' with. Neither the datasheets nor the vendor sources are in this
repository.

## afe_demo

```sh
afe_demo [-g /dev/gpioi2c | -i /dev/i2c-N] probe       # chips, capabilities
afe_demo setup ahd_720p25 2                            # every chip: inputs + 2-mux ports
afe_demo set 0 ahd_720p25                              # chip 0, every input
afe_demo port 0 0 0,1 ahd_720p25                       # chip 0 port 1: inputs 1,2
afe_demo status                                        # loss and detected format per input
afe_demo watch                                         # video loss once a second
afe_demo rd 0 0 0xA8                                   # raw register (chip, bank, reg)
afe_demo dump 0 0,1,5,9                                # whole banks, "bank reg value" lines
afe_demo coax 0 0 ahd_720p25 acp16 init menu 500 down  # input 1 at 720P25: coax set up, menu, down
afe_demo pic 0 0 ahd_720p25 brightness 70              # input 1's brightness (50: as the chip has it now)
```

Each run starts with no state. A port's clock follows its inputs' formats,
so `port` takes their format when `set` ran in an earlier invocation.
`dump` under the vendor module and then under `afe_demo setup` gives two
files to diff.

## Techpoint

Every Techpoint chip answers at 0x44-0x47 (8-bit 0x88-0x8E) with 0x28 at
0xFE, its part at 0xFF and its revision at 0xFD; the probe only reads
them there, so a Techpoint part is never confused with a Nextchip one
(whose addresses and ID registers differ) and the parts are told apart by
0xFF alone. Two IDs are shared by two names: Rockchip's `check_chip_id()`
reads 0x50 as "TP9950" (commented "tp2850") and 0x60 as "TP9951"
("tp2860"), and Techpoint's TP2825B driver prints "TP2850/TP9950" for
0x50; 0x32 is the TP9930's in Rockchip's driver and "tp2832" in its
comment. vigil names those chips "TP2850/TP9950", "TP2860/TP9951" and
"TP9930". No datasheet was found for any of them; nothing here has run on
hardware, and there is no qemu model of a Techpoint chip.

| chip | 0xFF (0xFD) | inputs | outputs (per source) | on a HiSilicon DVR SoC | driver |
|---|---|---|---|---|---|
| TP2802C, TP2802D | 0x02 (0, 1) | 4 | 8-bit BT.656/BT.1120, two ports | yes (BT.656) | `afe_tp2823.c` |
| TP2822 | 0x22 | 4 | two BT.656 ports, MUX_1CH/MUX_2CH/DDR_2CH | yes | `afe_tp2823.c` |
| TP2823 | 0x23 | 4 | the same | yes | `afe_tp2823.c` |
| TP2825B | 0x25 | 1 | BT.656 8-bit (embedded or separate sync), BT.1120 16-bit | yes (BT.656) | `afe_tp2825.c` |
| TP2850 / TP9950 | 0x50 | 1 (0x41: the input, `DEFAULT_VIN_CH`) | BT.656 8-bit, MIPI CSI-2 2-lane | yes (BT.656) | `afe_tp2825.c` |
| TP2860 / TP9951 | 0x60 | 1 | BT.656 8-bit, MIPI CSI-2 1/2-lane | yes (BT.656) | `afe_tp2825.c` |
| TP2855 | 0x55 | 4 | MIPI CSI-2 only (Rockchip's `input_type` TECHPOINT_MIPI, no parallel set-up) | **no** | `afe_tp_rk.c`, no port |
| TP2815 | 0x15 | 4 | MIPI CSI-2 only (the TP2855's code) | **no** | `afe_tp_rk.c`, no port |
| TP9930 | 0x32 | 4 | BT.1120 (TECHPOINT_DVP_BT1120): four channels on one bus | BT.1120 capture: unverified | `afe_tp_rk.c` |

### Support matrix (Techpoint)

| format | TP2802C/D | TP2822 | TP2825B, TP2850, TP2860 | TP2855, TP2815 | TP9930 |
|---|---|---|---|---|---|
| CVBS NTSC/PAL 960H | – | – | ✓ (0x35 bit 6: 960 wide) | – | – |
| TVI 720P25/30/50/60, 1080P25/30 | ✓ | ✓ | ✓ | – | – |
| AHD 720P25/30, 1080P25/30 | – | – | ✓ (STD_HDA) | ✓ | ✓ |
| CVI 720P25/30, 1080P25/30 | – | – | ✓ (STD_HDC) | – | – |
| AHD 3M18/25/30, 4M15/25/30, 5M12.5/20, 8M15 | – | – | ✓ | – | – |
| TVI 3M18.75, 4M15 (2688x1520), 4M25/30, 5M12.5/20, 8M15 | – | – | ✓ | – | – |
| CVI 4M25/30, 5M20, 8M12.5/15 | – | – | ✓ | – | – |
| one format per chip | no | no | (one channel) | no | yes |
| ports, mux | 2, 2 (fixed slots) | 2, 1 or 2 | 1, 1 | none | 1 (BT.1120), 4 |
| port clocks, MHz | 148.5 | 148.5, 297 (DDR_2CH) | 37.125 (960H), 74.25, 148.5, 297 | – | 148.5 (720P), 297 (1080P) |
| detection | 0x03 CVSTD, 0x01 loss/lock | the same | 0x2F 0x09 → 0x04 line code; TVI/AHD/CVI from 0x01, 0x94, 0x04 | 0x03 [2:0], 0x01 | 0x03 [2:0], 0x01 |
| picture | 0x10-0x14 per page | the same | 0x10-0x14 | none in the source | none in the source |
| coax | none | none | none | none | none |

New formats, appended to `afe_fmt_t` in one "Techpoint" block (the
newer Nextchip chips take its AHD 3M-8M15 ids too): TVI
720P50/60, 3M18 (18.75 fps, `tp2825B.h` TP2802_3M18), 4M15 (2688x1520),
5M12.5, 4M25/30 (2560x1440, QHD), 5M20, 8M15; AHD 3M25/30, 4M25/30,
5M20, 8M15; CVI 4M25/30, 5M20, 8M12.5, 8M15. That passed 32 formats, so
the caps masks (`in_fmts`, `partial_fmts`, `detect_fmts`) and
`AFE_FMT_BIT()` are 64-bit now. The mode table's classes (`hal_mode.h`)
stop at 5MP: the 8MP formats have no class there.

### How each is set

- **TP2802C/D, TP2822** (the TP2823's driver): `afe_init` is the
  module's load for the chip (`tp2802_comm_init()` per `id[]`, 720P25 on
  all channels, the PLL/ADC/soft resets); the TP2822's for each `output`
  mode, as the TP2823's ([above](#how-each-chip-is-set)), TP2822 values
  (0x22 0x38, 0x39 0x00, 0x3D 0x08 then 0x00, no 0x0B/0x23/0x38). A TVI
  format is `tp2802_set_video_mode()` and, on the TP2822 (and TP2823),
  `tp282x_SYSCLK_V1()`; only the TP2823 adds `TP2823_V1_DataSet()`. The
  driver's SD branch is the TP2823's alone, so the TP2822 and TP2802 take
  TVI only. The TP2823 gains TVI 720P50/60 (same functions, its
  `tbl_tp2802_720p50/60_raster`), at 148.5 MHz a port.
- **TP2802 ports.** The driver has no `output` for it; the TP2802C's
  load writes `tbl_tp2802_common_oe` (0x4B 0x10, 0x4C 0x32, 0x4D 0x0F,
  0x4E 0xFF). vigil reads 0x4B/0x4C as the TP2823's 0xF6/0xF7 slot
  nibbles: channels 1/2 on port 1, 3/4 on port 2, two to a port at 148.5
  MHz, so 2×720P25/30 only. That reading has no source: unverified, and
  the TP2802D's load writes neither register.
- **TP2825B, TP2850, TP2860** (Techpoint's TP2825B driver): `afe_init`
  is `tp2802_comm_init()` for the chip with `output` MUX656_8BIT (8-bit
  BT.656, embedded sync) and the module's default mode (TP2802_PAL in
  ArtInChip's copy); its PTZ receiver set-up (`TP2825B_RX_init`) is left
  out. A format is `tp2802_set_video_mode(mode, VIDEO_PAGE, std)`: TVI
  formats with STD_TVI, AHD with STD_HDA, CVI with STD_HDC; AHD/CVI 720P
  are the driver's 720P25V2/30V2 modes. The three chips differ in the
  TP2860's own AHD tables and SYSCLKs (`TP2860_A*_DataSet`,
  `TP2860_SYSCLK_A720P/A1080P`) and their output blocks (page 8). One
  port, one channel: `set_port` only checks; the clock follows the
  format (0x02 0xC8/0xCA/0xCF/0xD8 and the SYSCLK step).
- **TP2855, TP2815** (Rockchip): no load (the driver's own is its MIPI
  set-up). A channel's format is `tp2855_set_channel_reso()` for it:
  0xF5's SYS_MODE[ch] bit, the TVI values, then its "def ahd config":
  the result is AHD. Formats and detection only; `afe_set_port` refuses
  (no port).
- **TP9930** (Rockchip): one whole-chip table per format
  (`common_setting_148M_{720p,1080p}_{25,30}fps_regs`): every channel,
  the channel IDs, the BT.1120 output (0xF1-0xFB). One format for the
  chip, one port carrying the four channels in order at the mode's
  `link_freq_value`. Rockchip's PLL reset (`tp9930_pll_reset`) is called
  around stream start, not with a format: not taken.

### Detection

- TP2802/2822/2823: per page, 0x01 bit 7 loss (or 0x2F 0x08 and 0x04 ≥
  0x30), 0x01 & 0x68 locked, 0x03 [3:0] the TVI format (0 720P60, 1
  720P50, 2-5 1080P30/25, 720P30/25); SD only on the TP2823.
- TP2825B/2850/2860: 0x01 bit 7 loss, 0x60 locked (FLAG_HV_LOCKED);
  the format as the watchdog finds it: 0x2F 0x09, then 0x04's line code
  (0x7B 720P25, 0x67 720P30, 0x33 720P60, 0x3D 720P50, 0x52 1080P25,
  0x44 1080P30, 0x4E 3M18, 0x5C/0x5D 5M12.5 or TVI 4M15, 0x38/0x2E AHD
  3M25/30, 0x3A 5M20, 0x93/0x94 NTSC/PAL). Codes the watchdog tries two
  rasters for (0x67, 0x44, 0x52, 0x33, 0x3D, 0x5D) give the first,
  `guessed`. Locked and 0x01 & 0x64 = 0x60 is not TVI: 720P/1080P by
  0x94 (0xFF CVI, else AHD; 0x00 `guessed`, the driver's "HDC default"),
  3MP and up by 0x2F 0x0F, 0x04 > 0x30 AHD, else CVI. vigil does not
  run the watchdog's later steps (EQ, the HDC-default recheck).
- TP2855/2815/9930: 0x01 bit 7 loss, 0x03 [2:0] the raster; Rockchip
  reads no lock bit (its TP9930 compares 0x01 with 0x7A, "inaccuracy"):
  vigil takes 0x60 from the TP2825B driver. 0x03 does not tell TVI from
  AHD: the format is given as the AHD the driver sets, `guessed`.

### Discrepancies (Techpoint)

- **TP9950 vs TP2850.** Rockchip drives ID 0x50 over MIPI CSI-2 only
  (`techpoint_tp9950.c`); Techpoint's driver drives the same ID as
  "TP2850/TP9950" with BT.656 too (ArtInChip's copy loads it with
  SEP656_8BIT, commented "for TP2850"). vigil follows Techpoint's. Whether a TP9950-marked part has the
  parallel pins is not known.
- **TP9951 vs TP2860**: the same (Rockchip MIPI, Techpoint BT.656 too).
- **AHD 720P/1080P**: Techpoint's `TP2825B_A1080P25_DataSet` and
  Rockchip's "def ahd config" agree register for register on 0x0D, 0x20,
  0x21, 0x25, 0x26, 0x2C-0x2E, 0x30-0x33.
- **Default mode**: ArtInChip's copy of the TP2825B driver loads with
  TP2802_PAL (`DEFAULT_FORMAT`, their board's camera); vigil keeps it for
  `afe_init` and sets the format asked for after.
- **Coax**: none of the three sources has a command table; their PTZ
  ioctls send what the caller gives (`TP2802_SET_PTZ_DATA`). No coax on
  any Techpoint chip.

### Not driven

| chip | why |
|---|---|
| TP2824 | no usable source: [hardyyang74/scripts](https://github.com/hardyyang74/scripts) 0b9544e `c/driver/tp2824_reg.c` has empty 1080P set-ups; ID 0x24 stays unknown |
| TP2826, TP2827 | no source with register set-ups; only Xiongmai's Sofia carries Techpoint's driver for them, compiled (`tp28xx_v73`, its `TP2826_*`/`TP2827_*_DataSet` and branches on the ID through every function). Identified and reported (see "Chips found, not driven"): 0xFF 0x26, 0xFD 0x01, which Sofia names "TP2826", and "TP2827" only on two of its boards after a board-specific strap read (0xF1 bit 4), so vigil names it "TP2826/TP2827". Sofia also runs its Techpoint code for 0x26 with 0xFD 0x00, 0x10 and 0x18, unnamed |
| TP2827C | the same: 0xFF 0x27, 0xFD 0x0C, Sofia's "TP2827c"; reported, not driven |
| TP2830, TP2831 | no source: no driver on GitHub, in the SDKs here or in Sofia; the `TP2831_*_DataSet` functions in artinchip's TP2825B driver are that chip's modes under borrowed names. Techpoint's product list gives both parallel outputs (two BT.656 ports on the TP2830, four on the TP2831: usable on HiSilicon given a source). Their IDs are not in any source either; one answering is reported as "Techpoint part 0x.. rev 0x.." |
| TP2852 | no source found |
| TP2854 (TP2854B) | MIPI CSI-2 only in both sources, [bkleiner/hdzero-goggle-linux](https://github.com/bkleiner/hdzero-goggle-linux) d200845 `sunxi-vin/modules/sensor/tp2854b.c` and [Fneger/chip-driver](https://github.com/Fneger/chip-driver) 43c3556 `CameraAD/tp2854` (a Hi3519 board's MIPI code): not usable on a HiSilicon DVR SoC; not driven |
| TP2856 | only binaries: [openhisilicon/HIVIEW](https://github.com/openhisilicon/HIVIEW) `mod/mpp/3531d/ko/extdrv/hi_tp2856.ko` (and `hi_tp2854b.ko`), with headers `tp2854.h`/`tp2856.h`: no source |
| TP2830/2831/2833/2834 | not in this round's list |
## Nextchip's newer parts (NVP6168, NVP6158, NVP6188, Jaguar1)

### Sources

No datasheet of these was found (the six in hand are the older chips').
Everything comes from the vendor's driver source, as data
(`scripts/afe/nvp_vendor2.py`):

| chip | DEV_ID (bank 0 0xF4) | source |
|---|---|---|
| NVP6168C (2 ports), NVP6168 (4 ports) | 0xC0, 0xC1 | Nextchip's NVP6158 driver as Rockchip ships it, its NVP6168 paths: [rockchip-linux/kernel](https://github.com/rockchip-linux/kernel) `develop-5.10` 95a3ad8, `drivers/media/i2c/nvp6158_drv`: `nvp6158_common.h:33-37` (IDs), `nvp6158_drv.c` decoder init (NVP6168 block :194-286, ports :307-318), `nvp6158_video.c` `nvp6168_set_chnmode()`, `nvp6158_set_portmode()`, `nvp6158_video_eq.c` `nvp6168_set_equalizer()`, `__nvp6168_set_eq_ext_val()`, `nvp6168_eq_table.h`, `nvp6158_video_auto_detect.c` (`nvp6168_video_input_*`, `nvp6158_arrVfcType_raptor4`) |
| NVP6158 (4 ports) | 0xA1 | the same driver's NVP6158 paths (those of the NVP6158C, 0xA0), its 4-port system init and port numbering; the raptor3 SDK's `RAPTOR3_4PORT_R0_ID 0xA1 //6158` ([LanceJch/nvp6158](https://github.com/LanceJch/nvp6158) b2eef74 `common.h:48-51`) |
| NVP6188 | 0xD0, 0xD3 | Rockchip's V4L2 driver with Nextchip's values: rockchip-linux/kernel 95a3ad8 `drivers/media/i2c/nvp6188.c` (`check_chip_id` :2846, `common_setting_1458M_regs`, `nv6188_set_chn_*`, `nvp6188_manual_mode`, `nvp6188_auto_detect_fmt`, `nvp6188_auto_det_set`) |
| Jaguar1 (NVP6324) | 0xB0 | Nextchip's Jaguar1 driver: rockchip-linux/kernel 95a3ad8 `drivers/media/i2c/jaguar1_drv` (`jaguar1_drv.c` IDs :71-74, `video_decoder_init`, `vd_set_all`; `jaguar1_video.c` `vd_jaguar1_init_set` and its `vd_vi_*_seq1-9`; `jaguar1_video_table.h`, `jaguar1_cableA_video_eq_table.h`, `jaguar1_mipi.c`, `jaguar1_mipi_table.h`, `jaguar1_reg_set_def.h`); its V4L2 glue registers "nvp6324" (`jaguar1_v4l2.c:1446`) |

The same Jaguar1 driver is in many vendor SDKs (Rockchip RV1106/RK3506
SDKs, Allwinner's sunxi-vin `nvp6324`); the Allwinner firmware's
`nvp6324.ko` is the same part.

### Identification: 0xA0 and the "2-port Jaguar1"

The Jaguar1 driver accepts four IDs (`jaguar1_drv.c:71-78, 274-278`):
`JAGUAR1_4PORT_R0_ID 0xB0`, `JAGUAR1_2PORT_R0_ID 0xA0`,
`JAGUAR1_1PORT_R0_ID 0xA2` and `AFE_NVP6134E_R0_ID 0x80`, and treats all
of them alike. Those names and the last three values are the raptor3
(NVP6158 family) driver's list with 0xB0 in place of 0xA1: the raptor3
SDK has `RAPTOR3_4PORT_R0_ID 0xA1 //6158`, `RAPTOR3_2PORT_R0_ID 0xA0
//6158C`, `RAPTOR3_1PORT_R0_ID 0xA2` and the same `AFE_NVP6134E_R0_ID
0x80` (LanceJch/nvp6158 `common.h:48-51`), and Rockchip's NVP6158 driver
takes 0xA0 as the NVP6158C ("6158B AND 6158C USES THE SAME CHIPID",
`nvp6158_common.h:34`); "port" is the BT.656 output count, not the
inputs. So the "2-port Jaguar1" with the NVP6158C's ID is the NVP6158C
itself, which the Jaguar1 driver would mis-drive as a MIPI part. vigil
tells the parts apart by ID: 0xA0 NVP6158C, 0xA1 NVP6158, 0xB0 Jaguar1,
0xC0/0xC1 NVP6168C/NVP6168, 0xD0/0xD3 NVP6188. No source has a register
that would tell a MIPI chip answering 0xA0 from the NVP6158C; none names
one. 0x80 stays the NVP1918's (bank 1) and the NVP6134E is not driven.

### MIPI CSI-2 (NVP6188, Jaguar1)

`afe_caps_t.mipi_lanes` is the link's lane count (4; 0 for the BT.656
chips). Such a chip has one port, the link: slot n of a port is virtual
channel n and carries input n (both drivers fix the mapping); the
arbiter's channel enables (bank 0x20 0x00, `0x11 << ch` for each, the
Jaguar1's `mipi_video_format_set`/`arb_enable`, the NVP6188's 0xFF) are
the slots. `afe_port_rate_khz()` is the lane bit rate: the NVP6188's
table runs 1458 Mbit/s a lane (`NVP6188_LINK_FREQ_1458M`), the Jaguar1
756 (its default `jaguar1_mclk`) or 1242 ("for FHD*4ch") as the inputs
need. `half`, `dual_edge`, `phase` and `delay` are refused. `afe_plan()`
refuses MIPI chips: its plans are BT.656 ports.

### Support matrix (Nextchip's newer parts)

| format | NVP6168C / NVP6168 | NVP6158 (4-port) | NVP6188 | Jaguar1 |
|---|---|---|---|---|
| CVBS D1 (720H) | – (no EQ entry) | ✓ | – | ✓ (`AHD20_SD_SH720`) |
| CVBS 960H | P | ✓ | ✓ | – (its H960 entries are empty) |
| AHD 720P25/30 | P | ✓ | ✓ | ✓ |
| AHD 720P50/60 | – (no EQ entry) | ✓ | – | ✓ |
| AHD 960P25/30 (1280×960) | ✓ | – | ✓ | ✓ (`AHD20_720P_960P`) |
| AHD 1080P25/30 | ✓ | ✓ | ✓ | ✓ |
| AHD 1080P50/60 | ✓ (297 MB/s, both edges) | – | – | – |
| AHD 1080P12.5/15 (NRT) | ✓ (74.25 MB/s) | – | – | – |
| AHD 3M18, 4M15, 5M12.5 | ✓ | ✓ | – | – |
| AHD 3M25/30, 4M25/30, 5M20, 8M12.5/15 | ✓ (297, both edges) | – | – | – |
| AHD 8M7.5 | P | ✓ | – | – |
| TVI / CVI 720P25/30 | P | ✓ | – | ✓ |
| TVI / CVI 1080P25/30 | ✓ | ✓ | – | ✓ |
| outputs | 2 / 4 BT.656, 1-4 mux, 720N/1080N | 4 BT.656 | MIPI 4 lanes | MIPI 4 lanes |
| detection | raptor4 VFC (5+ch 0xF0) | as the NVP6158C | its NVP_RESO codes (5+ch 0xF0) | video loss only (0:0xA0) |
| picture | the NVP bank 0 layout | the same | the NVP layout (the family's, not in its source) | bank 0 reg+ch: 0x20/0x24/0x58/0x40/0x44/0x48 |
| coax | A-CP's RT/NRT command only (`afe_coax_rate`) | not implemented | not implemented | not implemented |

P: the driver's own table entry is set, but `__nvp6168_set_eq_ext_val`
(`nvp6158_video_eq.c:987-1891`) has no case for these plain modes (its
detection reports the 2EX_Btype SD, the 720P EX_Btype and the TVI/CVI HD
EX modes, whose pictures are twice as wide); they keep bank 0
0x22/0x30/0x34/0x5C and 5+ch 0x05/0x7B/0xB5 as the no-video mode left
them. New format ids, appended in one "Nextchip" block after the
Techpoint one: `ahd_1080p50`, `ahd_1080p60`, `ahd_960p25`, `ahd_960p30`,
`ahd_8m12`; `ahd_3m25`, `ahd_3m30`, `ahd_4m25`, `ahd_4m30`, `ahd_5m20`
and `ahd_8m15` are the Techpoint block's ([Formats](#formats)). TVI/CVI
4M-8M and TVI 720P50/60 have ids (Techpoint's) but these drivers do not
set them; TVI/CVI 720P50/60 on these chips and the NVP6188's "1300P"
are in the drivers but not driven here.

### How each is set

- **NVP6168C / NVP6168** (`afe_nvp6168.c`): `afe_init` is the decoder
  init's NVP6168 path: `nvp6158_common_init` (EACH_REG_SET, the PLL
  reset with 30 ms pauses), the NVP6168 block (channel reset 1:0x97,
  clock auto 1:0x7A 0x0F, 1:0xCA 0xFF, per channel 5+ch analog values,
  bank 0x13 detection limits, 9:0x96+0x20ch), the auto-detection set-up
  (13:0x30 0x7F, 0x70 0xF0...), then each channel's no-video mode
  (hide_ch, `nvp6168_video_input_no_video_set`, YC merge off) and the
  colour pattern's 0:0x78/0x79 (0x88, black, as on the NVP6158C). A format is `nvp6168_set_chnmode`:
  `nvp6158_set_chn_commonvalue` (FLD_INV, 5+ch 0x69/0xB8, YC merge on for
  the driver's "over 3M RT" list, `nvp6168_video_input_onvideo_set`), the
  6168 EQ table at distance 0 through the shared
  `__nvp6158_eq_*_set_value` field order, `__nvp6168_set_eq_ext_val`, the
  equaliser's tail (bank 0x11 cleared, 9:0x44, 5+ch 0x6E/0x6F, 0xB8
  0x39), the bank 9 restart, show_ch, the colour pattern's 5+ch
  0x2C/0x6A. The coax set-up is left out. Ports are the NVP6158C's
  (`nvp6158_set_portmode`, shared `nvp_uni_port_sel`, the same clock
  bytes): the 6168C sends on its ports 1 and 2, the 6168 on 0-3 (VPORT
  1:0xC0+2p, CH_OUT_SEL 1:0xC8+p/2's nibble, clock 1:0xCC+p, TM clock
  1:0xA0+p, enables 1:0xCA bits p and p+4); mixed slots as the
  driver's `4MUX_MIX` (`afe_fit`, above), with CVBS there as
  `AHD20_SD_H960_2EX_Btype` (its EQ table entry and
  `__nvp6168_set_eq_ext_val` case: `cvbs_*_960h_4x`), and a port of
  slots' TM clock the slot's kind, whatever its first input sends.
  Detection: NOVID 0:0xA8, H_LOCK 0:0xE2, the raptor4 VFC table at 5+ch
  0xF0; `afe_input_detect` is the no-video mode the init leaves each
  channel in (hide_ch, `no_video_set`, YC merge off). With
  `VIGIL_AFE_DEBUG` set, afe_host logs the classifier's raw code of an
  input whose signal it does not name.
- **NVP6158** (0xA1, `afe_nvp6158.c`): the NVP6158C's set-up with 1:0xCA
  0xFF ("NVP6158 HAS 4 PORTS") and ports 0-3.
- **NVP6188** (`afe_nvp6188.c`): `afe_init` is `nvp6188_video_init`:
  `common_setting_1458M_regs` (its modes all take it; the link left off),
  every channel through `nvp6188_manual_mode`'s default (1080P30, 13:0x70
  bit off), `nvp6188_auto_det_set` (30 ms pause). A format is
  `nvp6188_manual_mode`: 13:0x70/0x71 bit ch, `nv6188_set_chn_960h`,
  `_720p`, `_960p` or `_1080p`; their arbiter writes (0x20:0x01's two bits
  per channel, 0x12+2ch/0x13+2ch) are a separate triple per format, their
  step being 2. The port turns the arbiter's channels on. Detection reads
  the driver's codes; it has no lock register, so `locked` is "a code".
- **Jaguar1** (`afe_jaguar1.c`): `afe_init` is the module load
  (`video_decoder_init`: pads 4:0xA0-0xC3, clock delays, MIPI_V_REG_OFF,
  AGC off), `mipi_tx_init` at 756 Mbit/s for YUV 4:2:2 on 4 lanes, and
  `arb_init` with no channel enabled, `disable_parallel` (1:0xC8-0xCF 0)
  and `vd_pattern_enable`. A format is `vd_jaguar1_init_set` for a
  single-ended input: EACH_SET, the VO table's 1080P30 entry (as the
  driver takes for every format), `vd_vi_manual_set_seq1` to `seq9` with
  the VI table's entry, the SD and 960P extras, EQ stage 0 (cable A), then
  `mipi_video_format_set`'s frame option (0x21:0x3E/0x3F nibble) and
  arbiter scale. The coax set-up is left out. A port is vd_set_all's
  order: the transmitter at the rate the inputs need, `arb_init`, the
  channels' enables.

### Discrepancies and quirks

- **Jaguar1, the bank cache.** `vd_register_set` keeps its own idea of
  the selected bank and writes 0xFF only when it thinks the bank changes;
  `vd_vo_manual_mode_set` selects bank 0x13 by a direct write, which that
  cache does not see, so the next `REG_SET_1x7C_*_clk_auto_*` in
  `vd_vi_manual_set_seq1` goes to bank 0x13 0x7C, not bank 1. The tables
  follow what the driver sends (13:0x7C), which is what ran on its
  boards; `nvp_vendor2.py cjaguar1 --misses` lists such writes (this is
  the only one).
- **Jaguar1, frame option.** `mipi_frame_opt_set` keeps the other nibble
  for an odd channel but ORs the value in unshifted; every table value is
  0, so it makes no difference.
- **NVP6168 plain modes** (above, "P"): written as the table has them.
- **NVP6168C 1:0xCA.** The system init writes 0x66 ("ONLY HAS 2 PORTS"),
  the NVP6168 block right after 0xFF on both parts, and nothing turns a
  port off; vigil writes the same, `afe_set_port` sets the bits of the
  ports it uses, and after a plan only those stay on (`ports_only`, at
  the chip's own port numbers), as the AHB8008R-LME-NVT's stock
  application leaves them (0x22): there a chip's port 2 shares a pad with
  the other chip's port 1, and left on it made the other chip's inputs
  unreadable (docs/platforms/novatek.md).
- **NVP6188 0xD0/0xD3.** The driver takes both IDs and sets them up
  alike; no source says how they differ. It is sold as a 4K receiver, but
  no source has its 3M-8M set-up: only 960H, 720P, 960P, 1080P (and
  1300P) are driven.
- **Picture scales.** The NVP6188's picture registers are the family's
  NVP layout (its set-up writes the same 0:0x81/0x85 format codes and
  banks as the NVP6158C); the Jaguar1's are its VI table's colour
  registers with the NVP datasheets' steps for the same names. Neither
  scale is in its own source.

### Not driven

- **NVP6021**: not a decoder. Cvitek's SDKs drive it as a video *output*
  target, a BT.1120 panel (milkv-duo/duo-buildroot-sdk-v2
  `cvi_mpi/component/panel/cv181x/bt1120_nvp6021.h`): an AHD encoder.
- **0xA2**, the raptor3 SDK's 1-port part, and the NVP6134E (0x80): in the
  lists, with no set-up of their own in any source.
- **NVP6188C** (bank 0 0xD2): Xiongmai's Sofia identifies it ("6188c")
  next to the NVP6188's 0xD0 and gives neither any set-up
  (`fvideo_register`: "Register operation to 6188" with no operations);
  Rockchip's NVP6188 driver accepts 0xD0 and 0xD3 only. Reported, not
  driven.
- **Coax** on the 6158 family (`nvp6158_coax_protocol.c`, also used by
  the NVP6168) and the Jaguar1 (`jaguar1_coax_protocol.c`): not ported
  yet, as for the NVP6158C, but for the NVP6168's RT/NRT command
  (`nvp6158_coax_option_rt_nrt_mode_change_set`, after the transmitter's
  set-up for the channel's format, `nvp6158_coax_tx_init`, its values per
  AHD 1080P/3M/4M/5M format from `nvp6158_coax_table.h` at distance 0,
  generated with the set-ups into `afe_nvp6168_seq.c` by `nvp_vendor2.py`):
  `afe_coax_rate`. The camera menu and
  PTZ commands are not ported.

### Audio (the line out)

`afe_audio_out` sets a chip's audio up for the board's sound: its record
side the I2S/TDM master at 8 kHz, 16-bit, 16 channels (the SoC's port a
slave to it), its playback input on its DAC (bank 1 0x23 = 0x10), as the
driver's start-up does: `nvp6168_audio_init(1, 0, 16, 0, 0)` then
`nvp6158_audio_re_initialize` for the NVP6168 (which ends with 0x06 =
0x1B, one chip's stage, on every chip of a cascade too),
`nvp6158_audio_init(1, 0, 16, 0, 0)` for the NVP6158 (nvp6158_audio.c).
`afe_host_audio_out` runs it on every chip and again after each bring-up.
On the AHB8008R-LME-NVT both NVP6168Cs read back what was written and the
SoC's TDM port played on (its DMA advanced period by period); nothing was
plugged into the line out to listen. The NVP6158's has not run.

### Verified

The NVP6168C has run on an AHB8008R-LME-NVT (NT98321, two of them): an
AHD 1080P camera at 1080N in a 4-mux dual-edge slot, and a CVBS signal
(the box's own TV out, looped back) captured as `cvbs_pal_960h_4x`,
960x576 interlaced at 25 fps with no capture error, beside it on the same
port ([novatek.md](platforms/novatek.md#analog-inputs-on-na51068-dvrs)).
The classifier read 0xFF for that signal in every mode, the no-video
one too, and its picture decodes black; `cameras[].signal: cvbs` set it.
Whether the TV out sends a picture the classifier cannot name or the
classifier misses PAL there is not known yet. In the reduced-rate 8x1080P
plan (`ahd_1080p12`, 4-mux, 74.25 MHz slots) the same AHD 1080P25 camera
ran halved in its slot beside the CVBS one, every capture path running;
asked for 1080P12.5 over the coax (`afe_coax_rate`), it kept sending
1080P25 (the classifier stayed at 0x31): whether that camera takes A-CP's
RT/NRT command at all is not known, so no whole 1080P12.5 picture has run
yet. Nothing else has run (720P,
TVI, CVI cameras, the 4-port NVP6168, the NVP6188, the Jaguar1).
`tests/test_afe_nextchip2.c` checks the probe, the
set-ups' key registers, the ports and links, detection and the picture
against the driver lines it cites, on a fake bus.

## Candidates for later

Chips that DVR boards carry and that a source documents well; not
implemented in this round.

| chip | source | covers | licence |
|---|---|---|---|
| TW2815 (Techwell's older part, ID at 0x59) | Linux mainline `drivers/media/pci/solo6x10/solo6x10-tw28.c` sets it up for the SOLO6x10's own capture, not a BT.656 port; no datasheet found. Identified and reported now (0x59 [7:3] = 0x04 when 0xFF is no TW286x ID, as `solo_tw28_init`), not driven | 4 × D1 | GPL-2.0+ |
| CX26828 | HiSilicon Hi3520DV200 MPP 1.0.5.0 `mpp/extdrv/` (the tarball above) | 960H | vendor GPL |
| NVP1104 / 1108 / 1914C | the GM8136 SDK above; JUAN's `ad_nvp1108*` | older D1/960H | GPL-2.0 / none |

No source was found for these, so they are neither driven nor identified:
Richnex's RN6314, RN6318 and RN6574 (no driver in the HiSilicon SDKs, the
GM8136 or Novatek SDKs, Xiongmai's Sofia or on GitHub; the RN6752 has only
fragments for MIPI boards, and its ID registers are not known here);
Techwell's TW2804 (Linux's `drivers/media/i2c/tw2804.c` reads no ID), TW2802,
TW2823, TW2824, TW2834, TW2835, TW2837, TW2867 and TW2869. JUAN's
`ad_tw2826.c` (dulton/hidvr-git 964b614) is TW2868 code under that name.

The Techpoint chips without a usable source are listed under
[Techpoint](#techpoint), "Not driven"; the raptor3 1-port part under
[Nextchip's newer parts](#nextchips-newer-parts-nvp6168-nvp6158-nvp6188-jaguar1),
"Not driven".

## Plans: a mode on the chips (`afe_plan.c`)

The recorder's Mode asks for a class ("720P", "1080N", "960H"; the
`name` column above) on all of a board's inputs. `afe_plan.h`
turns that into the chips' terms, SoC-neutral:

- `afe_fmt_for(caps, name, rate30, signal, &half)`: the input format of
  the class the chip takes, PAL/25 or NTSC/30 (`rate30`), the signal asked
  for (AHD, TVI, CVI) where the chip has it, AHD otherwise; 720N and 1080N
  are AHD 720P and 1080P inputs on an X-format port (`half`). 50/60 fps
  and 8M7.5 belong to no class here; 1080P12.5/15, 3M18, 4M15 and
  5M12.5 only at a reduced rate (below).
- `afe_fmt_for_reduced(caps, name, rate30, signal, &half)`: the class at
  a reduced rate, below 25 fps: the family's half where the class has it
  (AHD 1080P12.5 for PAL, 1080P15 for NTSC), else its one reduced format
  (3M18, 4M15, 5M12.5; halved for "3M-N", "4M-N", "5M-N").
- `afe_plan_reduced(...)`: `afe_plan_ex`, and where the class's
  real-time format has no plan, its reduced one. On a chip that halves
  slot by slot a full-width one gets a port of slots too (`half` set,
  `pic` whole): AHD 1080P12.5 whole in each 74.25 MHz slot, a faster
  camera beside it halved. Every input stays in the plan: a larger class
  runs slower, never on fewer inputs. The platform reports the plan's rate
  to the Mode (`hal_mode_budget_t.analog_fps`: "8x1080P at 12 fps").
  `afe_host_reduced(1)` makes `afe_host_plan` and `afe_host_bringup` use
  it; Novatek's NA51068 does, the HiSilicon platforms do not yet.
- `afe_plan(devs, n, name, inputs, rate30, signal, max_khz, max_ports,
  &plan)`: the fewest inputs a port that carries them, on at most
  `max_ports` of the SoC's capture ports at `max_khz` each, from the
  chips' own byte rates (`afe_port_rate_khz`): on hi3520dv200 (two VI
  ports, 148.5 MHz on one edge), four 720P, 1080N, 720N or 960H inputs
  2-mux, two 1080P 1-mux, four 1080P not at all (297 MHz).
- `afe_plan_vote(seen, n, name, &rate30, &signal)`: the frame-rate family
  and signal most of the cameras already on the inputs send
  (`afe_detect` before the set-up), so a 720P30 camera gets 720P30.
- `afe_plan_apply(devs, n, &plan, &failed)`: the chips, initialised, set
  to the plan: every input at its format, the plan's ports.

`tests/test_dvr_plan.c` checks them, with hi3520dv200's side of the plan.

### Each input its own format (`afe_fit`, mixed slots)

A stock DVR shows whatever each camera sends, CVBS to the Mode's largest
class, in one Mode. The vendor's drivers do it with ports of mixed slots
(`4MUX_MIX`, `2MUX_MIX`: the NA51068 SDK's `nvp6158_kdrv.c` watchdog, and
Xiongmai's Sofia on the NVP6134): the port runs at the Mode's rate,
`slot_khz` x mux, and each input fills its slot exactly, whole or halved
(H_half per slot, bank 1 0xC0+2p's nibbles +8). A 1080P camera goes
halved (960x1080), a 720P one whole (1280x720), a CVBS one oversampled
four times and halved (`_4x`, 960x576 interlaced); a plain CVBS (37.125
MB/s) would leave its 74.25 MHz slot short, and the port refuses it
(`AFE_ECOMBO`).

`afe_plan` makes such a port where the plan halves and the chip has
`caps->mixed_slots` (the NVP6134 and the NVP6168C/NVP6168); its picture
(`plan.pic`, 1080N) is the most an input takes, in pixels, for the
capture's buffers. `afe_fit(dev, in, seen, want, cls, rate30, max_px)`
gives an input's format there: the camera's own (`seen`, from
`afe_detect`) where its slot carries it, else its oversampled form, else
the plan's class in that kind (`want`, the kind asked for, or the
camera's), else the kind's largest at the plan's rate; each within
`max_px` pixels (16-aligned). On the AHB8008R-LME-NVT's 8x1080N: 1080P
and 720P cameras as they are, any kind, CVBS as `_4x`; a 5M12.5 halved
(5M-N) fits the slot but not 1080N's pixels, a 5M20 (297 MB/s) no slot,
so both get AHD 1080P and the log says the camera is larger than the
Mode. A plan without slots (960H, 1080P) has no per-input choice:
`afe_fit` gives nothing and the input takes the Mode's class.

A channel set to one format does not tell a camera of another kind: the
NVP6168's classifier (5+ch 0xF0) reads 0xFF for a CVBS signal on a
channel set to AHD 1080P. The vendor's watchdog puts a channel with no
video in the chip's no-video mode (`nvp6168_set_chnmode(ch, UNKNOWN)`),
where any camera is classified, then sets the camera's format.
`afe_input_detect(dev, in)` is that mode (the driver's `detect_mode`;
`caps->novideo_fmt` the timing it sends meanwhile, 720P30's on the
NVP6168, which the capture takes while the channel waits).

**A camera's other rate.** An AHD camera of 2M and more switches between
its real-time and its reduced rate on A-CP's RT/NRT command
(`afe_coax_rate`; `afe_fmt_rate_twin` pairs 1080P25/12.5, 1080P30/15,
3M25-30/18, 4M25-30/15, 5M20/12.5). On a plan of slots
`afe_fit_rate(dev, in, seen, f, max_px, &nrt)` says which to ask for: the
other rate where its slot carries it with more pixels than `afe_fit`'s
`f` makes of the camera (a 1080P25 camera, halved in a 74.25 MHz slot, is
whole at 12.5 fps in an 8x1080P or 5M-N plan; a 1080P12.5 one, wider than
a 1080N plan's pictures, goes back to 25 there; a 5M20 one, which no slot
carries, to 5M12.5). `afe_host` asks once while the camera is plugged in,
the channel at the camera's format for the command, as Xiongmai's AHB80N
DVR application does ("2M RT to NRT", "3M 4M 5M RT to NRT" in its log
strings); the camera's new format is then told as any other change.

`tests/test_afe_nextchip2.c` (`test_6168_mixed`) checks it on two
NVP6168C: the plan, each kind's choice, the slots' H_half bits, the
pictures and lines, the no-video mode and back; `test_6168_reduced` the
reduced-rate plans (8x1080P12.5, 5M-N, 4M-N, 3M-N), the fitting and the
rate asked for in them, and the RT/NRT command's registers.

## Wiring it into hi3520dv200

`hi_video_pipe.c` drives the chips through the AFE; the vendor's modules
(`nvp6134_ex` and its `/dev/nc_vdec`, `nvp6114_ex`) are no longer used,
and must not be loaded beside vigild: two drivers on the chip would fight
over the bank register. The board loads `gpioi2c` (OpenIPC's
`open_gpio_i2c`), releases the chip's reset and clocks it
([hisilicon.md](platforms/hisilicon.md#hi3520dv200-nvr-and-a-dvr-with-analog-inputs)).

1. `afe_i2c_open_gpioi2c(&bus, NULL)` and `afe_probe()`, once, at the
   first `hal_caps()`: the chips found (the NVP6114 too, whose ID is in
   bank 1) decide the Mode's budgets (`hi_dvr_budget`: the classes a plan
   exists for, the inputs).
2. `hal_mode_set()` (before `hal_init`) gives the mode in force; the
   plan at PAL/25 sizes the common pools (`hi_dvr_pools`).
3. The first `capture:N` camera starts the pipeline: `afe_init()` on
   every chip (about 0.2 s), `afe_detect()` on every input and
   `afe_plan_vote()`, `afe_plan()` with VI's limits, `afe_plan_apply()`.
   On an NVP6134 with 4x AHD 720P25 that writes the vendor module's
   channel set-up and VPORT_1_SEQ 0x10, VPORT_2_SEQ 0x32, CH_OUT_SEL 2/2
   and 0x46 (148.5 MHz): what its `SET_OUTPORTMODE` with 2MUX_HD and chid
   0/1 produced on the board.
4. VI, VPSS and the encoders take the plan's picture
   (`afe_fmt_info(plan.pic)`: 1280x720, 960x1080, 960x576...) instead of
   a fixed 1280x720; VI's work mode and port mode follow the plan's
   multiplexing and rate.
5. Once a second `afe_video_loss()` on each chip, and `afe_detect()` on
   an input with a signal every few seconds: `hal_cap_status()`, the
   channel's "no signal" or detected format.

Run on the Xiongmai NVP6134 board at 4x AHD 720P25 ([Verified](#verified)):
`scripts/hisilicon/hi3520dv200-board-test.sh` compares the chip's registers under
the vendor's module and under vigil (`afe_demo dump`) and checks the rest.

## Wiring it into hi3521a

The same steps, SoC-neutral, in `src/platform/afe/afe_host.c`
(chips, plan set-up, signal thread, coax, picture), with
`hi3521a/hi3521a_pipe.c` for VI, VPSS and the encoders. The bus is the
SoC's I2C controller through Linux i2c-dev (`/dev/i2c-0`), in the
transfers its `i2c-hisilicon` driver takes (`afe_i2c_open_hisi`), not
`gpioi2c`: the OpenIPC kernel for this SoC has `CONFIG_I2C_CHARDEV` and the
SDK's decoder drivers sit on that bus. On images with vigild,
`load_hisilicon` loads neither `open_nvp6124` nor `open_tp2823`.

What the SDK's samples do with the NVP6124 on this SoC
(`sample_comm_vi.c`), and what vigil does the same:

- the chip's ports 3 and 4 (`portsel` 2 and 3) go to VI, chip after chip
  on VI devices 0-3 (`hi3521a_wire` sets `afe_dev_t.wired`);
- `SAMPLE_VI_MODE_8_720P`: 2MUX_HD on both (inputs 1-2 and 3-4), VI
  2-mux at 148.5 MHz (`DEV_ATTR_6114_720P_2MUX_BASE`), channels 4k and
  4k+2;
- `SAMPLE_VI_MODE_8_1080P`: 2MUX_FHD, 297 MHz of data on both edges of
  148.5 (`VI_CLK_EDGE_DOUBLE`): the plan (`afe_plan_ex`, up to
  `HI3521A_PORT_KHZ_DUAL`) takes both edges where a port would need 297
  MHz and the chip has such a mode, and VI's device follows;
- `SAMPLE_VI_MODE_16_960H` puts 4MUX_SD on both ports with the same four
  channels (its sixteen VI channels are eight inputs twice); vigil does
  not copy that: four 960H inputs take two ports 2-mux, or one 4-mux
  where VI has fewer ports.

The SDK has no sample for the TP2823 (its driver loads with
`output=MUX_1CH`); the NVP6124B is not in the SDK at all. Those two run
from their first port.

`afe_host_probe` logs each chip found ("analog decoder NVP6124B at 0x60
(rev 0): 4 inputs, 2 ports"); the Mode's budgets are the plans that exist
on the model's VI ports. Nothing of this has run on a board; in qemu-bench's
`hi3521a` machine, see [hisilicon.md](platforms/hisilicon.md#verified-2).

## Wiring it into hi3521dv100

As hi3521a, with `hi3521dv100/hi3521dv100_pipe.c`: `/dev/i2c-0` (the SDK
builds its `nvp6134_ex` for the SoC's I2C controller, `I2C_INTERNAL`, and
the kernel has `CONFIG_I2C_CHARDEV`), in the transfers its `i2c-hisilicon`
driver takes (`afe_i2c_open_hisi`: the plain two-message read is refused
there). The chip's ports go to VI in order (no `wire`). Up to four VI ports (two on the
Hi3520DV400) at 148.5 MHz on one edge (`HI3521DV100_PORT_KHZ`), each
device's byte of the bus by its parity (`SAMPLE_COMM_VI_SetMask`).

The SDK's demo boards of both chips carry one NVP6134; its other decoder
driver is a Techpoint TP2823; the AFE drives both (and the NVP6124(B) the
family's boards may carry). OpenIPC's image loads no vendor decoder
module on this family, so the chip is vigild's. With one NVP6134 on its two ports, four 1080P inputs have no
plan at 148.5 MHz a port (two of them do; four at 1080N or 720P do).
Nothing of this has run on a board.

## Wiring it into Novatek NA51068

The same `afe_host.c` steps, with `src/platform/novatek/nvt_cap.c` for the
capture host (`hd_videocap`) and the encoders, and each input at its own
camera's format (`afe_host_mixed`, above: on a plan of slots, the capture
told of each input's picture through `afe_host_on_input`, its VI
channel's norm set again and its lines remade); the details are in
[the Novatek page](platforms/novatek.md#analog-inputs-on-na51068-dvrs).
The bus is the SoC's FTIIC010 through Linux i2c-dev (plain two-message
reads, `afe_i2c_open_dev`): I2C 1 on NT98321 boards, I2C 0 on NT98323
ones, as Xiongmai's per-chip `fvideo` builds open them. Before vigild,
OpenIPC/opennovatek's `open_fvideo` must have given the chips their 27 MHz
clock (`ext0_clk` from `pll10`) and pulsed their reset (GPIO 106): without
it they hold their bus silent and vigil finds no chip. Which chip port
reaches which of the SoC's BT.656 pads is a per-board table in `nvt_cap.c`
(`afe_dev_t.wired` set from it).
