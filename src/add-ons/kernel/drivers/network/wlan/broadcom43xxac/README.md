<!--
Copyright 2026, Lionel Touati. All rights reserved.
Distributed under the terms of the MIT License.
SPDX-License-Identifier: MIT
-->

# broadcom43xxac — Broadcom BCM4360 802.11ac Wi-Fi Driver

`broadcom43xxac` is a PCI 802.11ac wireless driver for Broadcom BCM4360
adapters (`PCI 14e4:43a0`, core rev 42, AC-PHY rev 1, Radio 2069 rev 4).

## Firmware Requirements

Broadcom wireless firmware is proprietary and is **not** distributed in the
RenkuOS source tree. Before the driver can bring up the interface, you must
extract and install the three microcode / initvals files for core revision 42:

- `ucode42.fw`
- `ac1initvals42.fw`
- `ac1bsinitvals42.fw`

(If your adapter reports core revision 40, the driver requests `ucode40.fw`,
`ac0initvals40.fw`, and `ac0bsinitvals40.fw` instead.)

### Extracting Firmware with `b43-fwcutter`

On a Linux or BSD host (or any system with `b43-fwcutter` >= 019 installed):

1. Obtain Broadcom's `broadcom-wl` archive containing `wl_apsta.o`
   (for example `broadcom-wl-6.30.163.46.tar.bz2`, firmware revision 784;
   see the Linux Wireless `b43` firmware list at
   <https://wireless.docs.kernel.org/en/latest/en/users/drivers/b43/developers.html#list-of-firmware>).
2. Extract the firmware files into a temporary directory:

   ```sh
   tar xjf broadcom-wl-6.30.163.46.tar.bz2
   mkdir -p b43-fw
   b43-fwcutter -w b43-fw broadcom-wl-6.30.163.46.wl_apsta.o
   ```

   (`b43-fwcutter` writes the extracted `.fw` files under `b43-fw/b43/`.)

3. Copy the three files into RenkuOS's firmware directory:

   ```sh
   mkdir -p /boot/system/non-packaged/data/firmware/broadcom43xxac
   cp b43-fw/b43/ucode42.fw \
      b43-fw/b43/ac1initvals42.fw \
      b43-fw/b43/ac1bsinitvals42.fw \
      /boot/system/non-packaged/data/firmware/broadcom43xxac/
   ```

   The driver loads firmware through FreeBSD `firmware_get()`, stripping any
   leading `b43/` prefix, so files placed in either
   `/boot/system/non-packaged/data/firmware/broadcom43xxac/` or
   `/boot/system/data/firmware/broadcom43xxac/` are picked up automatically.

## Packaging

`broadcom43xxac` is packaged as the standalone optional package
`broadcom43xxac_wifi.hpkg` (see `src/data/package_infos/generic/broadcom43xxac_wifi`,
`build/jam/packages/Broadcom43xxAcWifi`, `build/jam/HaikuPackages`, and
`build/jam/repositories/Renku`) and is intentionally excluded from `haiku.hpkg`
and default `HaikuImage` builds per `DECISIONS.md` D3.

## Unit Tests

Host C99 unit tests (VHT MCS/rate tables, fallback ladder, RSSI clamping,
TX pause/off-channel gating, and `__ratelimit()`):

```sh
cc -std=c99 -Wall -Wextra -Werror -fsanitize=address,undefined \
  -Isrc/add-ons/kernel/drivers/network/wlan/broadcom43xxac \
  src/add-ons/kernel/drivers/network/wlan/broadcom43xxac/tests/test_b43ac_vht.c \
  -o /tmp/test_b43ac_vht && /tmp/test_b43ac_vht
```
