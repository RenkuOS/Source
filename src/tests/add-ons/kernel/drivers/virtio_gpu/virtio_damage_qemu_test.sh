#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# Integration test for accelerant damage reporting on virtio-gpu.
#
# Boots a RenkuOS image in QEMU with a virtio-gpu display, then measures
# how many full-frame copies the guest sends to the host (QEMU trace event
# virtio_gpu_cmd_res_xfer_toh_2d):
#
#   1. while the desktop is idle,
#   2. while the mouse moves (the screen must still be updated).
#
# With --direct, the image is expected to start a BDirectWindow application
# that draws to the frame buffer itself and prints DIRECT_STARTED to the
# serial log. Its drawing can't be reported, so the driver must keep copying
# while it runs, and the screen must change without any input.
#
# Usage: virtio_damage_qemu_test.sh <haiku-mmc.image> [--expect-idle-max N]
#        virtio_damage_qemu_test.sh <haiku-mmc.image> --direct
#
# Exit status 0 when the idle rate is at most N copies per second (default 5)
# and the screen changed while the mouse moved; with --direct, when the rate
# is at least 40 copies per second and the screen changed on its own.

set -euo pipefail

IMAGE="${1:?usage: $0 <haiku-mmc.image> [--expect-idle-max N]}"
IDLE_MAX=5
DIRECT=no
case "${2:-}" in
	--expect-idle-max) IDLE_MAX="${3:?}" ;;
	--direct) DIRECT=yes ;;
esac

WORK="$(mktemp -d /tmp/virtio-damage.XXXXXX)"
trap 'kill "$QEMU_PID" 2>/dev/null || true; [ -n "${KEEP:-}" ] || rm -rf "$WORK"' EXIT

cp "$IMAGE" "$WORK/disk.img"
cp /usr/share/OVMF/OVMF_VARS_4M.fd "$WORK/vars.fd"
MON="$WORK/monitor.sock"
TRACE="$WORK/trace.log"

qemu-system-x86_64 -machine q35,accel=kvm -cpu host -smp 2 -m 2048 \
	-drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd \
	-drive if=pflash,format=raw,file="$WORK/vars.fd" \
	-drive file="$WORK/disk.img",format=raw,if=none,id=hd0 \
	-device ahci,id=ahci -device ide-hd,drive=hd0,bus=ahci.0 \
	-vga none -device virtio-gpu-pci -device usb-ehci -device usb-tablet \
	-display none -serial file:"$WORK/serial.log" \
	-monitor unix:"$MON",server,nowait \
	-trace "virtio_gpu_cmd_res_xfer_toh_2d,file=$TRACE" &
QEMU_PID=$!

monitor() {
	printf '%s\n' "$1" | socat - UNIX-CONNECT:"$MON" >/dev/null
}

count_copies() {
	grep -c virtio_gpu_cmd_res_xfer_toh_2d "$TRACE" 2>/dev/null || true
}

# Wait for the desktop: Tracker draws for a while after app_server starts.
for _ in $(seq 1 90); do
	sleep 1
	grep -q "Desktop: Initialized\|app_server.*ready\|Tracker" "$WORK/serial.log" \
		2>/dev/null && break
done
sleep 20

if [ "$DIRECT" = yes ]; then
	for _ in $(seq 1 60); do
		grep -q DIRECT_STARTED "$WORK/serial.log" 2>/dev/null && break
		sleep 1
	done
	# DirectWindowStars asks first; "Start demo" is the default button
	sleep 5
	monitor "sendkey ret"
	sleep 5
	monitor "screendump $WORK/before.ppm"
	before=$(count_copies)
	sleep 10
	after=$(count_copies)
	monitor "screendump $WORK/after.ppm"
	sleep 1
	rate=$(( (after - before) / 10 ))
	changed=no
	cmp -s "$WORK/before.ppm" "$WORK/after.ppm" || changed=yes
	echo "copies/s while a direct window draws: $rate (min 40)"
	echo "screen changed without input: $changed"
	[ "$rate" -ge 40 ] && [ "$changed" = yes ]
	exit
fi

# 1. idle
before=$(count_copies)
sleep 10
after=$(count_copies)
idle_rate=$(( (after - before) / 10 ))

# 2. the screen must still follow changes
monitor "screendump $WORK/before.ppm"
for i in $(seq 1 20); do
	monitor "mouse_move 20 10"
	sleep 0.1
done
sleep 1
monitor "screendump $WORK/after.ppm"
sleep 1

changed=no
if ! cmp -s "$WORK/before.ppm" "$WORK/after.ppm"; then
	changed=yes
fi

echo "idle copies/s: $idle_rate (max $IDLE_MAX)"
echo "screen changed while the mouse moved: $changed"

[ "$idle_rate" -le "$IDLE_MAX" ] && [ "$changed" = yes ]
