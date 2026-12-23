#!/bin/sh
# SPDX-License-Identifier: MIT
# Adds BOOTIA32.EFI from a 32-bit image to an x86_64 image.
# usage: add-ia32.sh x86_64.iso x86_gcc2h.iso out.iso
set -eu
esp_offset() { python3 - "$1" <<'P'
import sys,struct
m=open(sys.argv[1],'rb').read(512)
for i in range(4):
    e=m[446+16*i:462+16*i]
    if e[4]==0xef: print(struct.unpack('<I',e[8:12])[0]*512); break
else: sys.exit("no EFI partition in MBR")
P
}
src=$(esp_offset "$2"); dst=$(esp_offset "$1")
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
mcopy -i "$2@@$src" ::/EFI/BOOT/BOOTIA32.EFI "$tmp/"
cp "$1" "$3"
# The image holds two copies of the ESP: the MBR partition and the
# El Torito image (/esp.image). Firmware may read either, so patch both.
# The line matched looks like this (columns 7 = platform, last = LBA):
#   El Torito boot img :   2  UEFI  y   none  0x0000  0x00   5760          34
cd_lba=$(xorriso -indev "$1" -report_el_torito plain 2>/dev/null |
    awk '/El Torito boot img/ && $7=="UEFI" {print $NF}')
[ -n "$cd_lba" ] || { echo "no El Torito UEFI entry" >&2; exit 1; }
for off in "$dst" $((cd_lba * 2048)); do
    mcopy -o -i "$3@@$off" "$tmp/BOOTIA32.EFI" ::/EFI/BOOT/
    mdir -i "$3@@$off" ::/EFI/BOOT
done
