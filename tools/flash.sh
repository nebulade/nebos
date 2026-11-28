#!/bin/sh
# Flash a NebOS USB image onto a stick.
#
#   make flash USB=/dev/sdX          (re-runs itself through sudo if needed)
#   make flash USB=/dev/sdX FORCE=1  (skip the USB/removable device check)
#   make flash FLASH_IMG=usb.img ... (legacy-BIOS-only image)
#
# Refuses to touch partitioned devices or devices with mounted filesystems,
# prints a summary and needs "yes" before writing anything.
#
# UEFI note: BOOTX64.EFI is unsigned, so Secure Boot must be disabled on a
# UEFI target.  Firmware that enforces Secure Boot may drop the stick from
# the boot menu entirely instead of showing an error, which looks like "the
# laptop does not recognise the USB stick".
set -eu

# Third argument (or IMG= in the environment) selects the image.  Passing it
# as an argument keeps it alive across the sudo re-exec below.  The default
# matches `make flash`: the dual-boot image with the UEFI ESP.
IMG=${3:-${IMG:-usb-efi.img}}
dev=${1:-}
force=${2:-}

# Return 0 when the image's MBR has an EFI System Partition (type 0xEF).
# Partition records start at byte 446; the type code is byte 4 of each.
img_has_esp()
{
	od -An -v -tx1 -j 446 -N 64 "$1" | awk '
		{
			for (i = 1; i <= NF; i++) {
				if ((n % 16) == 4 && $i == "ef")
					found = 1
				n++
			}
		}
		END { exit(found ? 0 : 1) }'
}

if [ -z "$dev" ]; then
	echo "usage: make flash USB=/dev/sdX [FORCE=1] [IMAGE]" >&2
	exit 1
fi

if [ ! -f "$IMG" ]; then
	echo "flash: $IMG not found (run 'make usb.img' first)" >&2
	exit 1
fi

if [ ! -b "$dev" ]; then
	echo "flash: $dev: not a block device" >&2
	exit 1
fi

command -v lsblk >/dev/null 2>&1 || { echo "flash: lsblk not found" >&2; exit 1; }

dev_type=$(lsblk -ndo TYPE "$dev" | tr -d ' ')
rm_flag=$(lsblk -ndo RM "$dev" | tr -d ' ')
tran=$(lsblk -ndo TRAN "$dev" | tr -d ' ')
model=$(lsblk -ndo MODEL "$dev" | tr -s ' ' | sed 's/^ *//;s/ *$//')
dev_size=$(lsblk -bndo SIZE "$dev" | tr -d ' ')
img_size=$(stat -c%s "$IMG")

case "$dev_type" in
part)
	echo "flash: $dev is a partition; pass the whole disk (e.g. /dev/sdb)" >&2
	exit 1
	;;
esac

# The image (MBR LBAs and every BPB/sector count) assumes 512-byte logical
# sectors.  On a 4K-native stick the firmware would read every partition at
# four times its real offset, so the ESP is never found.
log_sec=$(lsblk -ndo LOG-SEC "$dev" 2>/dev/null | tr -d ' ' || true)
if [ -z "$log_sec" ] && command -v blockdev >/dev/null 2>&1; then
	log_sec=$(blockdev --getss "$dev" 2>/dev/null || true)
fi
case "$log_sec" in
'' | 512)
	;;
*)
	echo "flash: $dev reports $log_sec-byte logical sectors, but $IMG is a" >&2
	echo "flash: 512-byte-sector image.  Firmware would read the partitions" >&2
	echo "flash: at the wrong offsets (and never find the ESP).  Use a" >&2
	echo "flash: 512e stick; there is no 4Kn conversion in the image." >&2
	exit 1
	;;
esac

if [ "$force" != "1" ] && [ "$tran" != "usb" ] && [ "$rm_flag" != "1" ]; then
	echo "flash: $dev does not look like a USB/removable device (TRAN=$tran RM=$rm_flag)" >&2
	echo "flash: pass FORCE=1 if you really mean it" >&2
	exit 1
fi

mounted=$(lsblk -nro MOUNTPOINT "$dev" | sed '/^$/d')
if [ -n "$mounted" ]; then
	echo "flash: $dev has mounted filesystems:" >&2
	echo "$mounted" | sed 's/^/  /' >&2
	echo "flash: unmount them first (e.g. sudo umount $dev?*)" >&2
	exit 1
fi

if [ "$dev_size" -eq 0 ]; then
	echo "flash: $dev reports 0 bytes - the kernel sees no medium" >&2
	echo "flash: the stick probably dropped off the bus; replug it into a direct" >&2
	echo "flash: port (not a hub) and watch 'lsblk' / 'journalctl -k -f'" >&2
	exit 1
fi

if [ "$dev_size" -lt "$img_size" ]; then
	echo "flash: $dev ($dev_size bytes) is smaller than $IMG ($img_size bytes)" >&2
	exit 1
fi

if img_has_esp "$IMG"; then
	uefi=1
else
	uefi=0
fi

# Print this before the sudo re-exec so it is visible before the password
# prompt, and again in the summary below.
if [ "$uefi" = 1 ]; then
	echo "flash: NOTE: $IMG has an EFI System Partition, but BOOTX64.EFI is"
	echo "flash: unsigned.  Secure Boot must be disabled on a UEFI target or"
	echo "flash: the firmware may not list the stick at all (not just fail):"
	echo "flash:   Framework  F2 > Security > Secure Boot (Enforce Secure Boot: Disabled)"
	echo "flash:   ThinkPad   F1 > Security > Secure Boot (Secure Boot: Disabled)"
	echo "flash: BitLocker/Device Encryption may ask for its recovery key after"
	echo "flash: the change."
else
	echo "flash: NOTE: $IMG has no EFI System Partition.  It boots only via"
	echo "flash: legacy BIOS/CSM; UEFI-only laptops (Framework, recent ThinkPad"
	echo "flash: T14/Yoga) will not list it.  Use usb-efi.img."
fi

# dd needs root; re-exec through sudo if we are not root yet.
if [ "$(id -u)" -ne 0 ]; then
	if command -v sudo >/dev/null 2>&1; then
		echo "flash: re-running with sudo..."
		exec sudo "$0" "$@"
	fi
	echo "flash: must run as root (no sudo found)" >&2
	exit 1
fi

echo "About to write $IMG ($img_size bytes) to:"
echo "  device: $dev"
echo "  size:   $dev_size bytes"
echo "  model:  ${model:-unknown}"
echo "  bus:    ${tran:-unknown} (removable=$rm_flag)"
if [ "$uefi" = 1 ]; then
	echo "  boot:   legacy BIOS + UEFI (ESP found; Secure Boot must be off)"
else
	echo "  boot:   legacy BIOS only (no ESP)"
fi
printf 'ALL DATA ON %s WILL BE DESTROYED. Type "yes" to continue: ' "$dev"
read -r answer
if [ "$answer" != "yes" ]; then
	echo "flash: aborted"
	exit 1
fi

echo "flash: writing..."
dd if="$IMG" of="$dev" bs=4M conv=fsync status=progress

echo "flash: syncing..."
sync

printf 'flash: verifying... '
if head -c "$img_size" "$dev" | cmp -s - "$IMG"; then
	echo "OK"
else
	echo "MISMATCH" >&2
	exit 1
fi

if [ "$uefi" = 1 ]; then
	echo "flash: done. UEFI boot: Secure Boot must be off; the stick then"
	echo "flash: appears as a UEFI/USB HDD boot option (F12 on Framework/ThinkPad)."
else
	echo "flash: done. Safe to remove $dev."
fi
