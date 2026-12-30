# HP ScanJet 200 SANE backend

A native Linux SANE backend for the **HP ScanJet 200** USB flatbed scanner
(`03f0:1c05`).  It talks directly to the scanner through `libusb` and does
not need the Windows driver, Wine, a Windows VM, or a Python runtime.

The backend was built by reverse engineering HP's `hpgt200.dll` driver and
using the USB protocol captures from
[kropochev/scanjet200](https://github.com/kropochev/scanjet200).

## Features

- Native C SANE backend integrated into `sane-backends`
- Color and grayscale scans, 8-bit output
- 75, 100, 150, 200, 300, 600, 1200 and 2400 dpi
- All four hardware CIS passes (300/600/1200/2400 dpi)
- Software crop via the standard SANE geometry options
- Automatic carriage homing, parking, and stuck-carriage recovery
- Flat-field shading calibration to remove vertical CIS banding and color cast
- No external runtime dependency beyond `libusb-1.0`

## Supported hardware

| Scanner | USB ID | Status |
| --- | --- | --- |
| HP ScanJet 200 | `03f0:1c05` | Supported and tested |

Only the HP ScanJet 200 is currently supported.  The backend identifies the
scanner by its USB vendor/product ID and claims interface 0.

## Supported scan modes

| Output resolution | Hardware pass used | Downsample factor |
| --- | --- | --- |
| 75 dpi | 300 dpi | 4×4 |
| 100 dpi | 300 dpi | 3×3 |
| 150 dpi | 300 dpi | 2×2 |
| 200 dpi | 600 dpi | 3×3 |
| 300 dpi | 300 dpi | 1×1 |
| 600 dpi | 600 dpi | 1×1 |
| 1200 dpi | 1200 dpi | 1×1 |
| 2400 dpi | 2400 dpi | 1×1 |

Supported modes: `Color`, `Gray`.  The bed geometry is 218 × 297 mm; the
default scan area is 210 × 297 mm.

## Quick start (Ubuntu/Debian)

These steps build the backend from a `sane-backends` source tree, install it
into the **system** SANE directories, add device permissions, and run the
first scan.

The package was tested against `sane-backends` commit `0d3b516` (SANE 1.2.1
development tree).  If you use a much newer `sane-backends`, the small
build-integration patch may need to be refreshed.

### 1. Install build dependencies

```sh
sudo apt update
sudo apt install -y \
  build-essential git autoconf automake libtool pkg-config \
  autoconf-archive gettext \
  libusb-1.0-0-dev libjpeg-dev libpng-dev libtiff-dev libxml2-dev
```

`autoconf-archive` is not strictly required because this repository bundles
the few macros `sane-backends` needs, but installing it is recommended.

### 2. Get the source trees

Keep `sane-backends` and this repository next to each other:

```sh
git clone https://gitlab.com/sane-project/backends.git
cd backends
git checkout 0d3b516
cd ..

git clone https://github.com/<your-github-user>/sane-hp200.git
cd sane-hp200
```

Skip the `sane-hp200` clone if you already have this folder locally.  If you
are using an existing `sane-backends` checkout, just adjust the path in the
next commands.

### 3. Apply the backend and build it

```sh
./scripts/build-in-sane-backends.sh ../backends
```

This script:

1. applies `patches/sane-backends-hp200.patch` to `sane-backends`,
2. copies the backend source, data tables, man page and protocol docs into
   the `sane-backends` tree,
3. runs `./autogen.sh`,
4. configures `sane-backends` with only the `hp200` backend enabled, and
5. builds `libsane-hp200`.

At the end it prints the path of the built module, for example:

```text
../backends/backend/.libs/libsane-hp200.so.1.2.1
```

### 4. Install the backend system-wide

```sh
sudo ./scripts/install-system.sh ../backends
```

This installs **only** the `hp200` backend module and its SANE config; it
does not replace your system `libsane`, `scanimage`, or other backends.  It
also verifies the install by running `scanimage -L`.

If your system SANE uses different directories, override them:

```sh
sudo SANE_MODDIR=/custom/lib/sane SANE_CONFDIR=/custom/etc/sane.d \
  ./scripts/install-system.sh ../backends
```

### 5. Give your user access to the USB device

Install the supplied udev rule once:

```sh
sudo install -m 644 scripts/60-hp-scanjet200.rules \
  /etc/udev/rules.d/60-hp-scanjet200.rules
sudo udevadm control --reload-rules
sudo udevadm trigger --subsystem-match=usb --action=change
```

If the scanner was already plugged in before installing the rule, unplug
and reconnect it once.  Verify:

```sh
lsusb -d 03f0:1c05
ls -l /dev/bus/usb/$(lsusb -d 03f0:1c05 | awk '{print $2"/"$4}' | tr -d ':')
```

The device node should end in `crw-rw-rw-`.

### 6. Verify SANE sees the scanner

```sh
scanimage -L
```

Expected output:

```text
device `hp200:usb' is a Hewlett-Packard ScanJet 200 flatbed scanner
```

### 7. Calibrate once with a clean white reference

Place a **clean, flat white A4 sheet** on the glass and close the lid, then
run:

```sh
scanimage --calibrate -n
```

`-n` tells `scanimage` to set options (triggering calibration) without
performing a final scan.  Calibration takes a few seconds and stores a
profile in:

```text
~/.config/sane/hp200/shading-300.bin
```

The 300 dpi profile covers scans at 75, 100, 150 and 300 dpi.  If you use
higher resolutions, calibrate those hardware passes too while the white
sheet is still on the glass:

```sh
scanimage --resolution 600  --calibrate -n
scanimage --resolution 1200 --calibrate -n
scanimage --resolution 2400 --calibrate -n
```

Run calibration as your **normal user**, not with `sudo`; the profile is
stored in your home directory.

> **Do I have to use A4?**  No.  The clean white backing of the scanner lid
> can also be used if it is flat, neutral white and completely clean.  A4
> paper is recommended because it is neutral, lies in contact with the glass
> like a real document, and does not carry lid ribs, scratches, or a cream
> color cast that would be baked into the profile.  See
> [Calibration and shading](#calibration-and-shading).

### 8. Scan

```sh
scanimage --resolution 300 --format=png -o scan.png
```

If you have more than one SANE scanner attached, add `-d hp200:usb`:

```sh
scanimage -d hp200:usb --resolution 300 --format=png -o scan.png
```

More examples:

```sh
# Color, 600 dpi, full page
scanimage -d hp200:usb --mode Color --resolution 600 \
  --format=png -o color-600.png

# Gray, 150 dpi, cropped area: left 10 mm, top 20 mm, 180×100 mm
scanimage -d hp200:usb --mode Gray --resolution 150 \
  -l 10 -t 20 -x 180 -y 100 --format=png -o crop.png

# TIFF output
scanimage --resolution 300 --format=tiff -o scan.tiff
```

## Calibration and shading

The HP ScanJet 200 uses a CIS sensor.  Individual sensor columns have
different sensitivity and black levels.  Without flat-field correction,
scans show vertical bands and a strong blue/purple cast.  HP's Windows
driver corrects this with calibration; this backend does the same.

Calibration performs two short passes:

1. **Dark pass**: captures the sensor with the illumination LEDs off.  This
   measures the per-column black level.
2. **White pass**: captures a uniform white reference.  This measures the
   per-column gain and white balance.

The two references are combined into a per-pixel correction:

```text
corrected = dark_level + ((raw - dark[column]) * gain) >> 16
gain      = ((target - dark_level) << 16) / (white[column] - dark[column])
```

Each profile belongs to one scanner unit and one hardware pass:

| Resolutions you scan at | Profile needed |
| --- | --- |
| 75, 100, 150, 300 dpi | `shading-300.bin` |
| 200, 600 dpi | `shading-600.bin` |
| 1200 dpi | `shading-1200.bin` |
| 2400 dpi | `shading-2400.bin` |

Profiles are stored at:

```text
$XDG_CONFIG_HOME/sane/hp200/shading-<dpi>.bin
```

or, when `XDG_CONFIG_HOME` is not set:

```text
~/.config/sane/hp200/shading-<dpi>.bin
```

Set `SANE_HP200_SHADING_DIR=/some/directory` to use another location.

If you change the scan head, replace the scanner, or get dust/streaks in
your reference, clean the glass/lid and run calibration again.  Calibration
overwrites the existing profile.

## Options

| Option | Values | Description |
| --- | --- | --- |
| `--mode` | `Color`, `Gray` | Output mode |
| `--resolution` | `75`, `100`, `150`, `200`, `300`, `600`, `1200`, `2400` | Output resolution in dpi |
| `-l` | 0..218 mm | Left edge of scan area |
| `-t` | 0..297 mm | Top edge of scan area |
| `-x` | 0..218 mm | Width of scan area |
| `-y` | 0..297 mm | Height of scan area |
| `--calibrate` | button | Capture dark/white references for the current resolution |

Use `scanimage -d hp200:usb -A` to list all device-specific options on your
system.

## Troubleshooting

### `scanimage -L` finds no scanner

Check that the scanner is connected and visible:

```sh
lsusb -d 03f0:1c05
```

Check the device node permissions:

```sh
ls -l /dev/bus/usb/001/032   # replace 001/032 with your bus/device
```

If you have not installed the udev rule, do so:

```sh
sudo install -m 644 scripts/60-hp-scanjet200.rules \
  /etc/udev/rules.d/60-hp-scanjet200.rules
sudo udevadm control --reload-rules
sudo udevadm trigger --subsystem-match=usb --action=change
```

Then unplug/replug the scanner and try `scanimage -L` again.  Also check
that `/etc/sane.d/dll.d/hp200` exists (or `hp200` is listed in
`/etc/sane.d/dll.conf`).

### `scanimage` still shows the old local version or fails to load `hp200`

Make sure you are not overriding the library/config search path in that
terminal:

```sh
unset LD_LIBRARY_PATH
unset SANE_CONFIG_DIR
which scanimage          # should be /usr/bin/scanimage
scanimage -L
```

### Vertical stripes, banding or blue/purple cast

Calibration is missing or was taken on a non-uniform surface for the
hardware pass you are using.  Clean the glass and reference surface, place a
clean white A4 sheet on the glass, close the lid, and recalibrate the
relevant resolution:

```sh
scanimage --resolution 300 --calibrate -n
```

Remember that 600, 1200 and 2400 dpi each need their own calibration pass.

### Calibration fails: “white paper does not cover the full sensor width”

The white sheet does not cover enough of the glass width, or something dark
is on the glass.  Use a white A4 sheet centered on the glass, or use a clean
white lid with the glass empty.  Make sure the lid is fully closed.

### Calibration fails: “sheet is too dark” or “lamp did not switch off”

- Make sure the white reference is actually white paper (not a dark cover or
  printed side).
- Clean the glass and lid.
- Retry; if it persists, unplug the scanner for a few seconds and reconnect.

### Scanner times out or carriage makes a grinding/stuck noise

The backend normally parks the carriage after every scan and attempts a
recovery pass if it is stuck.  If you interrupted a scan, wait a few seconds
for the pass to settle, then run a new scan or unplug/replug the scanner.
Do not obstruct the carriage.

### Out of disk space or temporary-file errors at 2400 dpi

The raw frame is buffered in a temporary file.  A full-page 2400 dpi scan
is several gigabytes.  Make sure your temporary directory has enough free
space, or scan a smaller cropped area.

### Build fails: `libusb-1.0` not found

Install the development package:

```sh
sudo apt install libusb-1.0-0-dev pkg-config
pkg-config --exists libusb-1.0 && echo OK
```

If `./autogen.sh` fails, install `autoconf-archive gettext` as listed in the
dependencies.  This repository also includes the required macros under
`compat-m4/`, and the apply script copies them into the `sane-backends` tree.

### Build fails because the `sane-backends` patch does not apply

The patch was generated against `sane-backends` commit `0d3b516`.  Check out
that revision or apply `patches/sane-backends-hp200.patch` manually to your
release.  The changes are limited to registering the new backend and its
files in the build system.

## How it works

The scanner is a Genesys GL843U2/GL848+ imaging controller using a
GL847-style vendor request protocol.  The backend:

1. Sends vendor control requests to read/write scanner registers.
2. Uploads gamma and slope tables to AHB/DRAM.
3. Replays captured init sequences for the selected hardware pass, patching
   `LINCNT` and `FEEDL` for the requested frame size.
4. Polls scan status (`0x100`) and reads raw frames from bulk endpoint
   `0x81` in chunks.
5. Applies shading correction, optional downsampling, color-to-gray
   conversion, tone mapping (sRGB), and cropping.
6. Parks the carriage back at home.

For the full protocol description, register map, init-pass details, shading
profile format, and frame decoding math, read:

- [docs/hp200/README.md](docs/hp200/README.md)
- [docs/sane-hp200.man](docs/sane-hp200.man)

## Repository layout

```text
backend/
  hp200.c                 Native SANE backend implementation
  hp200.conf.in           SANE config file template
  hp200_data.h            Generated register/init-sequence tables
  hp200_gen_data.py       Regenerates hp200_data.h from hp200_data/
  hp200_data/             Captured boot registers and init sequences
docs/
  sane-hp200.man          Man page
  hp200.desc              SANE model description
  hp200/README.md         Detailed protocol documentation
patches/
  sane-backends-hp200.patch  Build-system integration patch
scripts/
  apply-to-sane-backends.sh  Copy backend + apply build patch
  build-in-sane-backends.sh  Apply, configure and build
  install-system.sh          Install built module into system SANE
  uninstall-system.sh        Remove system installation
  60-hp-scanjet200.rules     udev rule for USB access
compat-m4/                Bundled autoconf-archive macros for ./autogen.sh
```

## Development

The generated table header is produced from the captured protocol data:

```sh
python3 backend/hp200_gen_data.py
```

`hp200_gen_data.py` uses only the Python standard library.  Rebuild with:

```sh
./scripts/build-in-sane-backends.sh ../backends
```

Debug USB capture progress with:

```sh
SANE_DEBUG_HP200=3 scanimage -d hp200:usb --resolution 300 -y 5
```

## Uninstall

```sh
sudo ./scripts/uninstall-system.sh
```

Optionally remove your calibration profiles and udev rule:

```sh
rm -rf ~/.config/sane/hp200
sudo rm -f /etc/udev/rules.d/60-hp-scanjet200.rules
sudo udevadm control --reload-rules
```

## FAQ

### Is the lid not already white? Why use A4 paper?

The lid's white backing can work if it is clean, flat, and neutral white.
A white A4 sheet is recommended because it is closer to real paper, lies
flat against the glass, and avoids baking lid ribs, scratches, dust, or a
cream color into the calibration profile.  If you calibrate with an empty
glass and closed lid and the results look clean, that is fine.

### Why calibrate every resolution?

The scanner uses different sensor readout modes for 300, 600, 1200 and 2400
dpi, and each mode needs its own column calibration.  The 300 dpi profile is
also used for 75/100/150 dpi downsampling; 600 dpi is also used for 200 dpi.

### Do I need the Windows driver or Python to scan?

No.  The installed backend is pure C and uses `libusb`.  Python is only
needed if you want to regenerate `hp200_data.h` from the captured tables.

### Does installing this overwrite my system SANE installation?

No.  `install-system.sh` copies only the `hp200` backend module, its config
file, and a `dll.d` snippet.  It does not touch the system `libsane`,
`scanimage`, or other backend modules.

## Credits and license

- Backend implementation: GPL-2.0-or-later
- Captured initialization sequences and boot table (`backend/hp200_data/`):
  MIT, from [kropochev/scanjet200](https://github.com/kropochev/scanjet200)
  (see `backend/hp200_data/LICENSE`)
- Bundled autoconf macros (`compat-m4/`): from the GNU Autoconf Archive,
  permissive license (notices retained in the individual files)
- Protocol research: reverse engineering of HP's `hpgt200.dll` for
  interoperability with the HP ScanJet 200

This project is not affiliated with or endorsed by HP.
