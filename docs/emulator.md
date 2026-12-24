# The emulator

`cic` is the one command. `cic --help` lists the groups; each has its own `--help`.

## Running a unit

A **unit** is an emulated car: a profile (which firmware, coding, flash and disk layout) plus its state in `var/units/<name>/`.

```sh
cic run [UNIT]                    # the stock car: default unit car, created from --profile (default f13-us) when new
cic run lab --headless --fresh    # no window; --fresh wipes the unit to its factory state first
cic run --enable-apps             # the app platform: Apps entry, supervisor, sshd and every app of car/apps (aa, doom, example)
cic run --shadow car              # shadow mode, see below
```

Without `--enable-apps` the unit is the car's firmware only: telnet and FTP as on the car, no platform, no supervisor, no sshd, no
apps. `--enable-apps` boots `cic-apps.ifs` (the unit image plus the platform shim underneath the unit's EFS_RO flash: the flash itself
is not written) and attaches a payload disk that `/etc/cic.sh` unpacks into the unit's `/mnt/hbuser` as the installer leaves a car:
`cicapps/` (supervisor, `app.sh`, every app from its `files.txt`), `openssh/` and one-use entropy pools. An app's `keep=` files
(its settings) are only written where the unit has none, so settings stay across runs. sshd accepts the emulator key
`var/emu-keys/client_ed25519` and your `~/.ssh/id_ed25519.pub`; the banner prints the `ssh` command, and `CIC_TARGET=emu[:UNIT]` car
tools use the same key. A unit's first boot (its factory boot) runs without `--enable-apps`.

| option | meaning |
|---|---|
| `--profile NAME` | profile of a new unit |
| `--headless` | no window; control with `cic ctl` |
| `--enable-apps` | the app platform, every app and sshd (above); `--aa-conf FILE` applies naa.conf lines to the `aa` app at this boot |
| `--shadow car\|SRC[,SRC..]` | shadow mode: the live read-only tap on the car, or recorded sources |
| `--fresh` | wipe the unit first |
| `--snapshot auto\|off\|refresh` | use, ignore, or re-create the boot snapshot |
| `--watchdog car\|off` | the HMI watchdog model (below) |

Developer tuning (boot delays, key timing, ports, watchdog periods) is in `emulator/cic.toml`; any value can be set for one run as
`CIC_<SECTION>_<KEY>`, for example `CIC_BOOT_NETDELAY=20`.

## Units

```sh
cic unit list                  # name, profile, ports, running or not
cic unit create NAME [--profile P]
cic unit info NAME             # profile, state directory, forwarded ports, last guard report
cic unit reset NAME            # back to the factory state
cic unit delete NAME
```

A unit keeps: the emulated flash (EFS_RO, equalizing, HBpersistence, logistics: copies of the dump's partitions), an 80 GB sparse HDD with the
car's six partitions, and the settings the HMI hands to devices outside the head unit. Tests use throwaway units in `var/eph/`.

Every session writes a **guard report**: the flash copies are compared with their start-of-session state, and a guest tripwire watches
`mount -uw` windows of EFS_RO and writes to the coding store. A change to equalizing, HBpersistence or logistics, or to an existing EFS_RO file,
is reported as FORBIDDEN; a new plugin directory inside a `mount -uw` window is ALLOWED. This is how installer rehearsals are judged.

## Controlling a running unit

`cic ctl [--unit NAME] ...` talks to the unit's control socket (`var/ctl/`):

`key NAMES [--hold S]` (enter MENU BACK OPTION RADIO CD NAV TEL up right down left) · `rot N` · `shot [NAME]` · `sh COMMAND` (guest shell) ·
`logs [console|mtp|aa|apps] [-n N]` · `wait-line PATTERN` · `wait-quiet` · `inj LINE` (a fake-mtp line, for example `rot 1` or `click`) ·
`reset` (IOC reset; disks keep their state) · `status` · `quit`.

## Snapshots

A snapshot is the whole emulated machine (CPU, RAM, devices) plus the unit's disk files at the moment the HMI is ready. `cic test` and a pristine unit (new, or
`--fresh`) restore it instead of cold-booting; a unit that has booted before always cold-boots, because a snapshot cannot stand in for
its own disks. The key is a hash of everything that changes what the guest sees (QEMU binary, image,
QEMU arguments, profile and flash dumps, the factory HDD, the `--enable-apps` payload, the tool's own sources), so the stock car and
`--enable-apps` keep separate snapshots, so a stale snapshot is never used. `cic snapshot list|prune|clear` manage the store in `var/snapshots/`.

## The HMI watchdog

On the car, `CicHighEceUsa*` expects a heartbeat from HmiMain and resets the unit when it stops. `fake-mtp -W` plays that chain (`--watchdog car`,
the default): a hung HmiMain (`slay -h` in the guest) resets the unit 60-90 s later, a dead one at once; the reset is `CIC-IOC-RESET` on the
console and a QMP `system_reset`, then the normal bring-up runs again. An HmiMain that dies before it has registered with the watchdog
(a plugin crashing in `create()`) resets nothing in this model. On the real unit this chain is inferred from the firmware; no on-car
watchdog test has been logged (untested). `--watchdog off` runs without the model; the car's own `NO_HMI_WATCHDOG` flag is modelled by
creating `/dev/shmem/NO_HMI_WATCHDOG` in the guest (`fake-mtp -N`; the former `--no-hmi-watchdog`).

## What is real, what is faked

Real (from your dump, unmodified): the root image's kernel and libraries, HmiMain and the HMI's data, the layer manager, the car's
ksh/inetd/ftpd/telnetd/io-net, and the EFS_RO tools.

Replaced, because the hardware or the other control units are absent:

| faked | by | notes |
|---|---|---|
| CPU/board | patched QEMU `r2d` machine with `-cpu sh7785` | SH7785 interrupt controller, timers, serial; a second RAM bank; migration for snapshots |
| display | QEMU SM501 model plus the guest driver `devg-qsm501` | host layer compositor, video overlay, car video chain model (deinterlace, capture) |
| iDrive controller (ch4) | `fake-ch4` | keys arrive on a serial channel from the window or `cic ctl`; a recording can be replayed |
| MOST/MTP side (other control units) | `fake-mtp` | startup queue, rule files for devices outside the unit (settings values), heartbeat watchdog, an inject file |
| OTF trace agent | `fake-otf` | accepts and logs trace writes |
| coding store | `fake-eeprom` | serves `/dev/eeprom/Coding/...` from files generated from the profile's coding; writes are dropped and logged |
| video capture | `devg-qsm501` | the I2C and capture functions the car's own `dev-videoctrl` calls; its video decoder chip is a register stand-in |
| video DSP (DM642) | `fake-dspipc` | `/dev/dspipc/dm642.0` as the car's `libdspipc.so` uses it, with the chip's picture size limit; decoding is done on the Mac |
| video displayable | `fake-root` | registers displayable 28, as `CicHighEceUsaRoot` does |
| phone on USB | QEMU `usb-android` | a phone with the Android Open Accessory switch, plugged in while the `adb forward` exists; the car's `io-usb` drives it |
| flash | two QEMU NV windows under `devf-ram` | byte copies of the dump's flash partitions; the emulator never has `/dev/fs0*` (the guest script aborts if it exists) |
| HDD | IDE disk image | the six qnx6 partitions, formatted on a unit's first boot |
| NIC | SMC91C111 with host forwards | ftp, ssh, telnet and the 7331 trace port on 127.0.0.1 |
| coding | synthetic best-evidence US coding | not read from the car; REMOTE_HMI active so that plugins load |

## Display size

The default profile boots the wide 1280x480 panel. The CIC High HMI also supports the 6.5" 800x480 panel: HmiMain takes its
displayable's size from the mode io-display reports, and the matching coding is `DISPLAY_VARIANTE=schmales_display`.

On the car `CicHighEceUsaRoot` links `/etc/system/config/display.conf` to `display_narrow.conf`; the emulator does not run Root,
so a profile brings the two inputs itself: its `coding.args` sets `DISPLAY_VARIANTE=schmales_display`, and a `display.conf` next
to its `profile.json` (same directives as `emulator/guest/drivers/display.conf`, with `xres=800`) is used as the image's
`/etc/system/config/display.conf` by `cic image build --profile NAME`. `fake-root` reads that file for its video displayable's
size too. The QSM501 driver has the 800x480 mode.

Android Auto on the narrow panel uses the main HD path (`cicaalive_hd` + `hdview`): it reads the screen size from
display.conf, and the phone draws the 800x480 UI in the top left of its 1280x720 stream. In the emulator:
- `emulator/guest/fakes/dspipc/fake-dspipc.c` accepts the HD image and 1280x720, receives the host-decoded RGBA5551 frames
  over the `cic-hostpipe` RX ring, writes them into the three 1280x480 surfaces from `/dev/shmem/aap.l1`, and exposes a
  flip in the cicaalive_hd CPR mailbox. `car/apps/aa/hd/emu.patch` also lets cicaalive_hd work without the Carmine PCI:
  the graphics paddr is passed to the decoder directly.
- `emulator/aahost/vidsink.py --hd-return` decodes the 1280x720 stream, crops it to 1280x480, converts RGB555 to RGBA5551
  and sends each picture back to the guest (it is the stand-in for the c64avc decoder).
- `devg-qsm501.c` advertises `DISP_LAYER_FORMAT_ARGB1555` in its layer query, so the layermanager can attach the 16-bit HD
  window in the emulator (it rejected 0x1710 before this).
This exercises the HD protocol and display path for the 6.5 profile; the decoder itself is ffmpeg here (the car runs the
c64avc blob), so colour conversion is not bit-identical. The acceptance tests' 1280px coordinates are not adapted.

## Features

- **MOIP lab**: the `fake-moip` guest service, a QEMU `moip` hostfwd, the virtual diagnostic gateway/ECU and the `moip_lab.py` client: see [emulator-moip-lab.md](emulator-moip-lab.md). It is a read-only teaching model, currently single-frame ISO-TP only.
- **Apps** (`--enable-apps`): the platform and its apps, see [native-apps.md](native-apps.md). Native Android Auto (`aa`) runs the
  car's files: its USB traffic goes through the emulated phone and a relay on the Mac to the phone's head-unit server
  (`adb forward tcp:5277 tcp:5277`), and what it feeds the video DSP is decoded on the Mac into an SM501 overlay. It needs the
  "Video chip patch" setting, as on a car ([native-apps.md](native-apps.md)). Doom (`doom`) needs your own WAD.
- **Shadow mode** (`--shadow`): real or recorded CIC bus data fed into the emulator, read-only toward the car. `cic run --shadow SRC`
  replays recordings (session files, `:7331` trace logs, ch4 dumps; comma-separated), `cic run --shadow car` runs the read-only tap
  `p_mirror` on a car over ssh (for a session with you present). The emulated menu's own requests (song title, call list names) get
  the reply the car gave to the same request. `prime:FILE` in the list adds the last state of an earlier session, for what the car sends
  only once (`--shadow prime:FILE,car`). Both record the session and print a report at the end;
  `cic shadow report SESSION` decodes a recorded session again. Notes: `car/tools/mirror/notes/`.

## Tests

`cic test [NAMES] [--jobs N] [--phone] [--keep] [--mode kill|suspend|idle]`. The boot tests run first and save the snapshots; the other
tests start from them. At most `[qemu] max_machines` QEMU processes run machine-wide. Results are in `var/runs/suite/<time>/`.
See [development.md](development.md) for what each test covers.
