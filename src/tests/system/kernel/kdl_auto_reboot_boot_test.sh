#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# End-to-end QEMU boot test for KDL inactivity auto-reboot:
# Injects the built kernel_x86_64 and kdl_reboot_timeout=3 into a temp copy of
# an x86_64 image, triggers KDL via /bin/kernel_debugger on boot 1, leaves KDL
# idle, and asserts that KDL automatically reboots into boot 2.
#
#   kdl_auto_reboot_boot_test.sh [<image>] [<kernel>] [<bfs_shell>] [<package>]
set -uo pipefail

IMAGE="${1:-generated.x86_64/haiku-nightly.image}"
KERNEL="${2:-generated.x86_64/objects/haiku/x86_64/debug_1/system/kernel/kernel_x86_64}"
BFS_SHELL="${3:-generated.x86_64/objects/linux/x86_64/release/tools/bfs_shell/bfs_shell}"
PACKAGE_TOOL="${4:-generated.x86_64/objects/linux/x86_64/release/tools/package/package}"
TIMEOUT_SECS="${TIMEOUT_SECS:-3}"
WORK=""
QEMU_PID=""

cleanup() {
	if [ -n "${QEMU_PID}" ]; then
		kill -9 "${QEMU_PID}" 2>/dev/null || true
		wait "${QEMU_PID}" 2>/dev/null || true
	fi
	if [ -n "${WORK}" ]; then
		rm -rf "${WORK}"
	fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

if ! [[ "${TIMEOUT_SECS}" =~ ^[1-9][0-9]*$ ]]; then
	echo "FAIL: invalid TIMEOUT_SECS=${TIMEOUT_SECS}"
	exit 1
fi

command -v qemu-system-x86_64 >/dev/null 2>&1 \
	|| { echo "FAIL: qemu-system-x86_64 not found in PATH"; exit 1; }

for f in "${IMAGE}" "${KERNEL}" "${BFS_SHELL}" "${PACKAGE_TOOL}"; do
	[ -e "${f}" ] || { echo "FAIL: missing ${f}"; exit 1; }
done

WORK="$(mktemp -d /tmp/kdl-e2e.XXXXXX)" \
	|| { echo "FAIL: mktemp -d failed"; exit 1; }
case "${WORK}" in
	*[[:space:],\"\']*)
		echo "FAIL: unsafe characters in temporary directory path: ${WORK}"
		exit 1
		;;
esac

cp "${IMAGE}" "${WORK}/disk.img" || exit 1

HAIKU_PKG=$(echo "ls /myfs/system/packages" | "${BFS_SHELL}" "${WORK}/disk.img" \
	| awk '{ if ($NF ~ /^haiku-.*\.hpkg$/) { print $NF; exit } }')
if ! [[ "${HAIKU_PKG}" =~ ^haiku-[A-Za-z0-9._~+-]+\.hpkg$ ]]; then
	echo "FAIL: unexpected or missing haiku package name: ${HAIKU_PKG}"
	exit 1
fi

mkdir -p "${WORK}/pkg" || exit 1
printf 'cp /myfs/system/packages/%s :%s\nquit\n' \
	"${HAIKU_PKG}" "${WORK}/${HAIKU_PKG}" \
	| "${BFS_SHELL}" "${WORK}/disk.img" >/dev/null || exit 1

cp "${KERNEL}" "${WORK}/pkg/kernel_x86_64" || exit 1
"${PACKAGE_TOOL}" add -f -C "${WORK}/pkg" "${WORK}/${HAIKU_PKG}" kernel_x86_64 \
	|| { echo "FAIL: package add kernel_x86_64 failed"; exit 1; }

cat > "${WORK}/kernel_settings" <<SETTINGS
serial_debug_output true
kdl_reboot_timeout ${TIMEOUT_SECS}
SETTINGS

cat > "${WORK}/job" <<'JOB'
job x-vnd.RenkuOS-kdl_auto_reboot_test {
	launch /bin/sh /boot/system/settings/kdl_auto_reboot_test.sh
	on initial_volumes_mounted
}
JOB

{
	printf 'TIMEOUT_SECS=%s\n' "${TIMEOUT_SECS}"
	cat <<'SCRIPT'
marker=/boot/home/kdl_auto_reboot_e2e_marker
if [ -e "${marker}" ]; then
	for i in 1 2 3 4 5 6 7 8 9 10; do
		[ -s /var/log/previous_syslog ] && break
		sleep 1
	done
	if grep -aqF -- "kdl_auto_reboot_e2e" /var/log/previous_syslog 2>/dev/null; then
		echo "kdl_auto_reboot_e2e: prev_syslog_ok" > /dev/dprintf
	fi
	echo "kdl_auto_reboot_e2e: rebooted_ok" > /dev/dprintf
else
	echo "1" > "${marker}"
	sync
	/bin/kernel_debugger "kdl_non_panic_check @! continue"
	echo "kdl_auto_reboot_e2e: non_panic_continued_ok" > /dev/dprintf
	echo "kdl_auto_reboot_e2e: entering KDL" > /dev/dprintf
	/bin/kernel_debugger "kdl_auto_reboot_e2e @! kdl_timeout ${TIMEOUT_SECS}"
fi
SCRIPT
} > "${WORK}/script"

printf '%s\n' \
	"rm /myfs/system/packages/${HAIKU_PKG}" \
	"cp :${WORK}/${HAIKU_PKG} /myfs/system/packages/${HAIKU_PKG}" \
	"mkdir -p /myfs/home/config/settings/kernel/drivers" \
	"cp :${WORK}/kernel_settings /myfs/home/config/settings/kernel/drivers/kernel" \
	"mkdir -p /myfs/system/settings/launch" \
	"cp :${WORK}/job /myfs/system/settings/launch/kdl_auto_reboot_test" \
	"cp :${WORK}/script /myfs/system/settings/kdl_auto_reboot_test.sh" \
	"sync" \
	"quit" \
	| "${BFS_SHELL}" "${WORK}/disk.img" >/dev/null \
	|| { echo "FAIL: failed to install test artifacts into image"; exit 1; }

KVM_FLAGS=()
if [ -r /dev/kvm ] && [ -w /dev/kvm ]; then
	KVM_FLAGS=(-enable-kvm -cpu host)
fi

SERIAL_LOG="${WORK}/serial.log"
: > "${SERIAL_LOG}"

qemu-system-x86_64 \
	"${KVM_FLAGS[@]}" \
	-m 1024 -smp 2 \
	-drive file="${WORK}/disk.img",format=raw,if=virtio \
	-display none \
	-serial file:"${SERIAL_LOG}" &
QEMU_PID=$!

for ((t = 0; t < 120; t++)); do
	if grep -aqF -- 'kdl_auto_reboot_e2e: rebooted_ok' "${SERIAL_LOG}"; then
		break
	fi
	if ! kill -0 "${QEMU_PID}" 2>/dev/null; then
		echo "FAIL: QEMU exited prematurely"
		tail -n 40 "${SERIAL_LOG}"
		exit 1
	fi
	sleep 1
done

kill -9 "${QEMU_PID}" 2>/dev/null || true
wait "${QEMU_PID}" 2>/dev/null || true
QEMU_PID=""

check_pattern() {
	if ! grep -aqF -- "$1" "${SERIAL_LOG}"; then
		echo "FAIL: missing expected log pattern: $1"
		echo "--- serial tail ---"
		tail -n 60 "${SERIAL_LOG}"
		exit 1
	fi
}

check_pattern "kdl_auto_reboot_e2e: non_panic_continued_ok"
check_pattern "Welcome to Kernel Debugging Land"
check_pattern "Will automatically reboot after ${TIMEOUT_SECS} seconds of inactivity"
check_pattern "No input for ${TIMEOUT_SECS} seconds, rebooting..."
check_pattern "kdl_auto_reboot_e2e: rebooted_ok"

echo "PASS: KDL inactivity auto-reboot E2E verified (${TIMEOUT_SECS}s timeout)"
