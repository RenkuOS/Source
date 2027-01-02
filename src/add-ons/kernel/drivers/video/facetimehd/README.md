<!-- SPDX-License-Identifier: MIT -->

# Apple FaceTime HD Camera Driver (`facetimehd`)

Kernel PCIe driver and Media Kit video producer add-on for the Broadcom BCM1570
(`14e4:1570`) PCIe FaceTime HD webcam found in 2013–2017 Intel MacBooks.

## Required and Optional Firmware Files

The BCM1570 has no persistent on-board firmware storage and requires proprietary
Apple firmware at runtime. These files cannot be distributed with RenkuOS.

| File | Status | Purpose |
| --- | --- | --- |
| `firmware.bin` | **Required** | ISP firmware uploaded to S2 DDR on first open |
| `*_01XX.dat` | Optional (recommended) | Per-sensor color and lens-shading calibration |

### Install Locations on RenkuOS

Place `firmware.bin` (and your sensor's `.dat` file, if available) in any of
the following directories (searched in order):

1. `/boot/system/non-packaged/data/firmware/facetimehd/` *(recommended)*
2. `/boot/home/config/non-packaged/data/firmware/facetimehd/`
3. `/boot/system/data/firmware/facetimehd/`

The driver loads firmware lazily when `/dev/video/facetimehd/0` is first opened,
so you can install the files without blocking boot.

## How to Obtain the Firmware Files

### Option 1: Extract automatically with `facetimehd-firmware` (Linux/BSD/macOS host)

The easiest method is using [`patjak/facetimehd-firmware`](https://github.com/patjak/facetimehd-firmware),
which downloads only the needed byte ranges from Apple's official macOS 10.12.6
update package, verifies hashes, and extracts both `firmware.bin` (v5.60.0) and
all 11 sensor calibration `.dat` files:

```sh
git clone --depth 1 https://github.com/patjak/facetimehd-firmware.git
cd facetimehd-firmware
make
```

Copy the resulting `firmware.bin` and `*_01XX.dat` files into
`/boot/system/non-packaged/data/firmware/facetimehd/` on RenkuOS.

### Option 2: Copy from an existing Linux installation

If you already run Linux with the `facetimehd` driver on the same MacBook, copy
`/lib/firmware/facetimehd/firmware.bin` (and any `*_01XX.dat` files) to
`/boot/system/non-packaged/data/firmware/facetimehd/`.

### Option 3: Extract from your local macOS or Boot Camp installation

- **Firmware (`firmware.bin`):** Embedded inside macOS's
  `/System/Library/Extensions/AppleCameraInterface.kext/Contents/MacOS/AppleCameraInterface`
  (on macOS Big Sur and later, this resides on the APFS **System** volume, not
  the Data volume). See the
  [facetimehd firmware extraction guide](https://github.com/patjak/facetimehd/wiki/Get-Started#firmware-extraction).
- **Calibration files (`*_01XX.dat`):** Embedded in Apple's Windows Boot Camp
  driver `AppleCamera64.exe` (`AppleCamera.sys`). See the
  [calibration extraction guide](https://github.com/patjak/facetimehd/wiki/Extracting-the-sensor-calibration-files).

## Sensor-to-Calibration File Mapping

When the camera is first opened, the driver logs the detected sensor IDs to
`/var/log/syslog` (`facetimehd: sensor ID XXXX:YYYY`):

| `sensor_id1` | `sensor_id0` / Model | Calibration File |
| --- | --- | --- |
| `0x0164` | any | `8221_01XX.dat` |
| `0x0190` | any | `1222_01XX.dat` |
| `0x0248` | `(id0 >> 4) == 5` / other | `1575_01XX.dat` / `1571_01XX.dat` |
| `0x8830` | any | `9112_01XX.dat` |
| `0x9770` | MacBookAir | `1771_01XX.dat` |
| `0x9770` | MacBookPro (`id0 == 4` / other) | `1874_01XX.dat` / `1871_01XX.dat` |
| `0x9774` | `id0 == 4` / `5` / other | `1674_01XX.dat` / `1675_01XX.dat` / `1671_01XX.dat` |

## Usage

- **Device node:** `/dev/video/facetimehd/0`
- **Media Kit add-on:** `facetimehd.media_addon` exposes the camera as
  **Apple FaceTime HD Camera** (`B_MEDIA_RAW_VIDEO`, `B_RGB32`) with
  Brightness, Contrast, Saturation, Hue, and Auto White Balance controls.
