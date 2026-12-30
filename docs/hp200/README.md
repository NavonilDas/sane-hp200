# HP ScanJet 200 USB protocol

This document describes the reverse-engineered scanner protocol used by the
`sane-hp200` backend.  It was derived from static analysis of HP's
`hpgt200.dll` and from the USB captures published in `kropochev/scanjet200`
(MIT).  The implementation lives in `backend/hp200.c`; generated protocol
tables are in `backend/hp200_data.h`.

## USB device

- Vendor/product: `03f0:1c05` (HP ScanJet 200), interface 0.
- Bulk OUT: endpoint `0x02`.
- Bulk IN: endpoint `0x81`.
- Interrupt IN: endpoint `0x83` (not used by this backend).
- Vendor requests are sent to the device with request type
  `bmRequestType = 0x40` (host-to-device) or `0xc0` (device-to-host),
  `bRequestType` recipient device.

## Control request layer

The Windows driver (`hpgt200.dll`, GL843U2/"Tulip") uses a small set of
vendor requests, also found in the Genesys GL847/GL848 family:

### Register write

```
bmRequestType 0x40, bRequest 0x04
wValue = 0x83 | (addr > 0xff ? 0x100 : 0)
wIndex = 0
data   = [addr & 0xff, value]      (2 bytes)
```

Several `(addr, value)` pairs may be packed into one 64-byte request with
`wValue = 0x83`.

### Register read

```
bmRequestType 0xc0, bRequest 0x04
wValue = 0x8e | (addr > 0xff ? 0x100 : 0)
wIndex = 0x22 + ((addr & 0xff) << 8)
length = 2
reply  = [value, 0x55]
```

The trailing `0x55` is the success marker.

### AHB / DRAM buffer access

An 8-byte header is sent as a control OUT request, followed by bulk data:

```
header = <uint32 address><uint32 length>    (little endian)
control OUT: bRequest 0x04, wValue 0x82, wIndex 1 (write) or 0 (read)
```

- Write: header with address `0x01000000 + n * 0x200` (gamma tables) or
  `0x10000000 + n * 0x4000` (slope tables), followed by bulk OUT on `0x02`.
- Read: header with address `0x10000000` and requested byte count, followed
  by bulk IN on `0x81`.

### `0x8c` command

```
bmRequestType 0x40, bRequest 0x0c
wValue = 0x8c
wIndex = command index
data   = command payload
```

Boot sends indices `0x10` (`[0x0b]`), `0x13` (`[0x0b]`) and `0x17`
(`[0x8b, 0x09]`).

## Boot sequence

1. Write the 217 static `(register, value)` pairs in `hp200_boot_regs`
   (from `hp200_data/boot.json`, captured from the HP driver).
2. Send the three `0x8c` commands above.
3. Upload three linear 16-bit gamma tables (`0, 1, ..., 255`) to AHB
   addresses `0x01000000 + channel * 0x200`; write registers `0xbd = 0x00`
   and `0xbe = 0x07`.
4. Upload the 118-byte slope table to five AHB regions
   `0x10000000 + n * 0x4000` (`n = 0..4`), surrounding the uploads with
   `0xa0`/`0x3c` GPIO writes and writing `0xa4`, `0xaa`, `0xac`, `0xae`,
   `0xb0` to zero after each table.  These GPIO writes are required for
   the CIS to be clocked correctly.

## Hardware passes and captured init programs

The CIS supports four optical passes.  The Windows driver captures form
long USB operation scripts (`hp_300.txt` / `.bin`, etc.) containing control
OUT/IN and bulk OUT/IN operations:

| dpi  | samples/line | hardware lines | page rows | feed (`FEEDL`) | chunk bytes |
| ---- | ------------ | -------------- | --------- | -------------- | ----------- |
| 300  | 2580         | 10524          | 3508      | 543            | 196080      |
| 600  | 5160         | 21048          | 7016      | 489            | 1042320     |
| 1200 | 10320        | 42096          | 14032     | 552            | 1032000     |
| 2400 | 20640        | 84168          | 28056     | 552            | 1032000     |

Before replaying a script for a crop, the backend patches two 24-bit
register groups in the captured payload:

- registers `0x25..0x27` (`LINCNT`): number of single-color lines to scan,
  set to `capture_rows * 3` (three color lines per image row);
- registers `0x3d..0x3f` (`FEEDL`): park-to-page offset, taken from the
  table above.

The script ends at the write `0x0f = 0xff`, which starts the pass.  Output
resolutions are produced by choosing the cheapest hardware pass and
averaging an integer scale of samples (`300 -> 75/100/150`, `600 -> 200`,
etc.).

## Motion and status

- `0x101` carriage status: bit `0x08` is the home sensor, bit `0x01` is
  motor running.  Home/ready means `(status & 0x08) && !(status & 0x01)`.
- Park command: write `0x0a = 0x40`, `0x01 = 0xc0` (twice), then wait for
  home.  There is no separate go-home command; a short dummy pass
  (`LINCNT = 120`) recovers a stuck carriage.
- `0x100` scan/DRAM status: after start it transitions `0xb2 -> 0x36 ->
  0x33`.  Image data is flowing when `(value & 0x01) && !(value & 0x80)`.
- Valid-word counter: 4-byte read from `0x102`.

## Frame capture

For each chunk:

1. Poll `0x100` until the data-ready condition is set.
2. Send the bulk read header `{0x10000000, want}` on control request
   `0x04`, `wValue = 0x82`, `wIndex = 0`.
3. Read exactly `want` bytes from bulk IN endpoint `0x81`.  The final chunk
   is shortened to the remaining frame size.

Raw sample format: 16-bit big-endian words.  Each image row consists of
three consecutive planes (R, G, B), each `samples_per_line` words.  The CIS
is mounted mirrored, so logical column `x` is sensor column
`samples_per_line - 1 - x`.

## Shading calibration

The CIS has large per-column gain and dark-level differences.  Without
correction they appear as vertical bands and a strong colour cast.  The
backend captures two short reference passes per hardware resolution:

1. **Dark pass**: the same init script with bit `0x10` of every register
   `0x03` write cleared (`LAMPPWR`), so the LEDs stay off.  The first 20
   rows are discarded and the remaining rows are averaged per channel and
   sensor column.
2. **White pass**: a normal lamp-on pass over a clean white A4 sheet.
   Middle rows are averaged per channel and column.

Validation rejects a dark median above 16384 (lamp did not switch off), a
white target that is too dark, or more than 1% of the 210 mm scan area
having insufficient white-dark separation.

The shading profile is saved in a small binary format (`SJSH`, compatible
with `kropochev/scanjet200`):

```
"SJSH"
uint16 width, uint16 target
uint16 white[3][width]       (little endian, sensor column order)
"DARK"
uint16 dark_level
uint16 dark[3][width]
```

Profiles live in `$XDG_CONFIG_HOME/sane/hp200/shading-<dpi>.bin`, or
`$HOME/.config/sane/hp200/shading-<dpi>.bin` when `XDG_CONFIG_HOME` is not
set.  `SANE_HP200_SHADING_DIR` overrides the directory.  The SANE
`calibrate` button option creates a profile for the currently selected
resolution:

```sh
scanimage -d hp200:usb --resolution 300 --calibrate -n
```

Each sample is corrected before averaging:

```
dark_level + ((raw - dark[ch][sensor]) * gain) >> 16
gain = ((target - dark_level) << 16) / (white[ch][sensor] - dark[ch][sensor])
```

Dead columns (`white - dark <= 256`) pass through uncorrected.  A profile
is per scanner unit and per hardware pass; 300 dpi covers 75/100/150 and
600 dpi covers 200.

## Decoding

1. Skip the rows above the requested top coordinate.
2. Apply shading correction per sensor column when a valid profile is
   loaded.
3. For each requested output row, average `scale` hardware rows and, for
   downsampled resolutions, `scale` columns.
4. Convert to grayscale with `(R*77 + G*150 + B*29) >> 8` when Gray mode is
   selected.
5. Build a 16-bit LUT.  With a profile, white is the calibration target and
   black is the lesser of the frame's 0.5th percentile and 10% of white;
   without a profile, the LUT uses the frame's 2nd and 98th percentiles.
   Encode with the sRGB transfer curve.
6. Crop horizontally to the requested top-left/bottom-right geometry.
