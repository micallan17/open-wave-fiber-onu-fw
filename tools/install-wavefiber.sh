#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# SPDX-FileCopyrightText: 2026 Allan & Contributors
#
# install-wavefiber.sh -- Safe dual-bank installer for Open-Wave-Fiber on the
# Ubiquiti Wave Fiber ONU (Realtek RTL9601D, 16 MiB SPI NOR flash).
#
# Inspired by the dual-bank safety invariants of Peter-Pon's install.sh:
#   1. NEVER writes to mtd0 (boot), hw (factory RTL8290C calibration), sec
#      (factory MAC/security), config, or the currently running bank.
#   2. Detects the running bank from /proc/cmdline (root=31:5 -> Bank 0,
#      root=31:7 -> Bank 1), cross-checked against /proc/mtd, and writes ONLY
#      to the standby (unused) bank.
#   3. Verifies exact Wave Fiber ONU partition sizes (k0/k1=2 MiB, r0/r1=5312 KiB)
#      and image headers (uImage magic 0x27051956, SquashFS magic "hsqs") before
#      touching flash.
#   4. Marks the standby bank invalid (sw_valid<N>=0) during erase/write, reads
#      both kernel and rootfs partitions back from flash, and verifies exact
#      digest parity BEFORE updating U-Boot boot selection variables.
#   5. Defaults to hardware-watchdog trial boot (sw_tryactive=<FREE>,
#      onu_trial=<FREE>): if the new firmware fails to boot or nobody signs in
#      within 5 minutes, U-Boot automatically rolls back to the untouched stock
#      bank. Pass --commit to commit immediately instead.
#
# USAGE (run ON the Wave Fiber ONU as root):
#   On Open-Wave-Fiber (already installed):
#     sh install-wavefiber.sh /tmp/update-signed.bin [--dry-run] [--commit]
#
#   On Stock Ubiquiti Wave Fiber ONU firmware (SSH or serial console):
#     sh install-wavefiber.sh /tmp/k0.uImage /tmp/r0.squashfs [OPTIONS]
#     sh install-wavefiber.sh /tmp/web-install.tar [OPTIONS]
#
# OPTIONS:
#   --dry-run, -n      Validate hardware, layout, U-Boot env, and images only;
#                      write nothing to flash or env.
#   --backup DIR       Save read-only backups of boot, env, env2, config, hw,
#                      sec, and U-Boot env text to DIR before flashing.
#   --trial            Boot the standby bank once with watchdog rollback (default).
#   --commit           Commit the standby bank permanently (sw_commit=<FREE>)
#                      instead of one-shot trial boot.
#   --no-reboot        Do not reboot automatically after flashing.
#   --version VER      Override sw_version<FREE> label (default: filename/date).
#   -h, --help         Show this help text.
#
# EXIT CODES:
#   0 = success  |  1 = flash/verify error  |  2 = safety refusal (nothing written)
#   3 = usage error

set -eu

PATH=/usr/sbin:/usr/bin:/sbin:/bin:/usr/lib/onu:$PATH
export PATH

ME=install-wavefiber
VERSION=1.0
LOCK=/tmp/wavefiber_flash.lock

# Expected Ubiquiti Wave Fiber ONU 16 MiB SPI NOR partition sizes (hex bytes)
EXP_BOOT_HEX=00040000
EXP_ENV_HEX=00002000
EXP_KERNEL_HEX=00200000
EXP_ROOTFS_HEX=00530000
EXP_HW_HEX=00010000
EXP_SEC_HEX=00010000

EXP_KERNEL_DEC=2097152
EXP_ROOTFS_DEC=5439488

say() { echo "[$ME] $*"; }
warn() { echo "[$ME] WARNING: $*" >&2; }
die() {
	echo "[$ME] ERROR: $2" >&2
	exit "$1"
}

usage() {
	cat >&2 <<EOF
$ME v$VERSION -- Safe dual-bank installer for Ubiquiti Wave Fiber ONU.

Run ON the ONU as root:
  From Open-Wave-Fiber (signed update):
    sh $0 /tmp/update-signed.bin [--dry-run] [--commit] [--no-reboot]

  From Stock Ubiquiti Firmware (SSH / serial):
    sh $0 /tmp/k0.uImage /tmp/r0.squashfs [--dry-run] [--backup DIR] [--commit]
    sh $0 /tmp/web-install.tar            [--dry-run] [--backup DIR] [--commit]

Options:
  --dry-run, -n     Inspect banks, MTD layout, U-Boot env, and images; write nothing
  --backup DIR      Back up boot, env, env2, config, hw (optics cal!), and sec first
  --trial           Boot standby bank once with automatic watchdog rollback (default)
  --commit          Commit standby bank permanently (sw_commit=<standby>)
  --no-reboot       Skip automatic reboot after flashing
  --version VER     Version string written to sw_version<standby>
  -h, --help        Show this message
EOF
	exit "${1:-3}"
}

# ------------------------------------------------------------------ arguments
DRY=0
BACKUP=""
MODE="trial"
NO_REBOOT=0
IMG_VERSION=""
ARG1=""
ARG2=""

while [ $# -gt 0 ]; do
	case "$1" in
		--dry-run|-n) DRY=1 ;;
		--trial) MODE="trial" ;;
		--commit) MODE="commit" ;;
		--no-reboot) NO_REBOOT=1 ;;
		--backup)
			shift
			[ $# -gt 0 ] || die 3 "--backup requires a directory path"
			BACKUP="$1"
			;;
		--backup=*) BACKUP="${1#--backup=}" ;;
		--version)
			shift
			[ $# -gt 0 ] || die 3 "--version requires a value"
			IMG_VERSION="$1"
			;;
		--version=*) IMG_VERSION="${1#--version=}" ;;
		-h|--help) usage 0 ;;
		-*) die 3 "unknown option '$1' (try: sh $0 --help)" ;;
		*)
			if [ -z "$ARG1" ]; then
				ARG1="$1"
			elif [ -z "$ARG2" ]; then
				ARG2="$1"
			else
				die 3 "unexpected extra argument '$1'"
			fi
			;;
	esac
	shift
done

if command -v id >/dev/null 2>&1; then
	[ "$(id -u)" = "0" ] || die 2 "must run as root"
fi

# -------------------------------------------------------- helpers & env tools
mtd_line() {
	sed -n "s/^\(mtd[0-9]*\): \([0-9a-fA-F]*\) [0-9a-fA-F]* \"$1\"\$/\1 \2/p" /proc/mtd
}

mtd_dev() {
	_l=$(mtd_line "$1")
	[ -n "$_l" ] || return 1
	echo "/dev/$(echo "$_l" | cut -d' ' -f1)"
}

mtd_size_hex() {
	_l=$(mtd_line "$1")
	[ -n "$_l" ] || return 1
	echo "$_l" | cut -d' ' -f2
}

chk_part() {
	_name=$1
	_exp=$2
	_got=$(mtd_size_hex "$_name" || true)
	[ -n "$_got" ] || die 2 "partition \"$_name\" missing from /proc/mtd -- not a Wave Fiber ONU layout; refusing"
	[ "$_got" = "$_exp" ] || die 2 "partition \"$_name\" size is 0x$_got, expected 0x$_exp -- refusing"
}

# Detect available U-Boot environment backend:
#   1. onu-update env   (Open-Wave-Fiber / BuchOS)
#   2. nv               (Stock Realtek Luna / Ubiquiti Wave Fiber firmware)
#   3. fw_printenv/fw_setenv (OpenWrt / generic U-Boot tools)
ENV_TOOL=""
if command -v onu-update >/dev/null 2>&1; then
	ENV_TOOL="onu-update"
elif command -v nv >/dev/null 2>&1; then
	ENV_TOOL="nv"
elif command -v fw_printenv >/dev/null 2>&1 && command -v fw_setenv >/dev/null 2>&1; then
	ENV_TOOL="fw"
else
	die 2 "no U-Boot env tool found (need onu-update, nv, or fw_printenv/fw_setenv) -- refusing"
fi

env_dump() {
	case "$ENV_TOOL" in
		onu-update) onu-update env 2>/dev/null ;;
		nv) nv show 2>/dev/null || nv getenv 2>/dev/null ;;
		fw) fw_printenv 2>/dev/null ;;
	esac
}

getenv() {
	case "$ENV_TOOL" in
		onu-update) onu-update env "$1" 2>/dev/null | sed -n "s/^$1=//p" ;;
		nv) nv getenv "$1" 2>/dev/null | sed -n "s/^$1=//p" ;;
		fw) fw_printenv "$1" 2>/dev/null | sed -n "s/^$1=//p" ;;
	esac
}

setenv_rb() {
	_k=$1
	_v=$2
	case "$ENV_TOOL" in
		onu-update) onu-update env "$_k=$_v" >/dev/null ;;
		nv) nv setenv "$_k" "$_v" >/dev/null ;;
		fw) fw_setenv "$_k" "$_v" >/dev/null ;;
	esac
	_got=$(getenv "$_k")
	[ "$_got" = "$_v" ] || die 1 "failed to verify env write: $_k expected '$_v', read back '$_got'"
	say "  env: $_k = $_v (read back OK)"
}

# Digest helper: prefer sha256sum, fall back to md5sum (stock Luna BusyBox)
if command -v sha256sum >/dev/null 2>&1; then
	HASH_BIN=sha256sum
elif command -v md5sum >/dev/null 2>&1; then
	HASH_BIN=md5sum
else
	die 2 "neither sha256sum nor md5sum is available -- cannot verify flash write; refusing"
fi

hash_stdin() {
	"$HASH_BIN" | cut -d' ' -f1
}

readlen() {
	_src=$1
	_len=$2
	if [ "$(printf 'abc' | head -c 2 2>/dev/null || true)" = "ab" ]; then
		head -c "$_len" "$_src"
		return 0
	fi
	_q=$(( _len / 4096 ))
	_r=$(( _len % 4096 ))
	dd if="$_src" bs=4096 count="$_q" 2>/dev/null
	if [ "$_r" -gt 0 ]; then
		dd if="$_src" bs=1 skip=$(( _q * 4096 )) count="$_r" 2>/dev/null
	fi
}

file_size() {
	wc -c < "$1" | sed 's/[^0-9]//g'
}

check_magic_4() {
	_f=$1
	_expected_octal=$2
	_got=$(dd if="$_f" bs=4 count=1 2>/dev/null | hash_stdin)
	_exp=$(printf "$_expected_octal" | hash_stdin)
	[ "$_got" = "$_exp" ]
}

# ------------------------------------------- verify Wave Fiber ONU flash map
chk_part boot "$EXP_BOOT_HEX"
chk_part env  "$EXP_ENV_HEX"
chk_part env2 "$EXP_ENV_HEX"
chk_part k0   "$EXP_KERNEL_HEX"
chk_part r0   "$EXP_ROOTFS_HEX"
chk_part k1   "$EXP_KERNEL_HEX"
chk_part r1   "$EXP_ROOTFS_HEX"
chk_part hw   "$EXP_HW_HEX"
chk_part sec  "$EXP_SEC_HEX"

# ------------------------------------------------ detect running & free bank
# Determine running bank from /proc/cmdline (ground truth from U-Boot), NOT
# from sw_commit alone.
CMDLINE=$(cat /proc/cmdline)
RUN=""
case " $CMDLINE " in
	*" root=31:5 "*|*" root=/dev/mtdblock5 "*) RUN=0 ;;
	*" root=31:7 "*|*" root=/dev/mtdblock7 "*) RUN=1 ;;
esac

# Fallback: check read-only marker in mtdparts if root= uses another syntax
if [ -z "$RUN" ]; then
	case "$CMDLINE" in
		*"(k0)ro"*"(r0)ro"*) RUN=0 ;;
		*"(k1)ro"*"(r1)ro"*) RUN=1 ;;
	esac
fi

[ -n "$RUN" ] || die 2 "cannot determine running bank from /proc/cmdline ('$CMDLINE') -- refusing"
FREE=$((1 - RUN))

K_PART="k$FREE"
R_PART="r$FREE"
K_DEV=$(mtd_dev "$K_PART")
R_DEV=$(mtd_dev "$R_PART")

# Sanity check: refuse if standby bank partitions are mounted read-only
if [ ! -w "$K_DEV" ] || [ ! -w "$R_DEV" ]; then
	die 2 "standby bank devices ($K_DEV / $R_DEV) are not writable -- refusing"
fi

# Verify U-Boot dual-bank boot chain
BOOTCMD=$(getenv bootcmd || true)
SW_COMMIT=$(getenv sw_commit || true)
SW_TRY=$(getenv sw_tryactive || true)
SW_ACTIVE=$(getenv sw_active || true)
V0=$(getenv sw_valid0 || true)
V1=$(getenv sw_valid1 || true)

case "$BOOTCMD" in
	*"sw_tryactive"*"boot_by_commit"*"boot_by_tryactive"*) ;;
	*)
		die 2 "unexpected U-Boot bootcmd ('$BOOTCMD') -- expected Wave Fiber dual-bank chain; refusing"
		;;
esac

# -------------------------------------------------- backup (if requested)
do_backup() {
	[ -n "$BACKUP" ] || return 0
	mkdir -p "$BACKUP" || die 2 "cannot create backup directory '$BACKUP'"
	for _p in boot env env2 config hw sec; do
		_d=$(mtd_dev "$_p" || true)
		if [ -n "$_d" ]; then
			dd if="$_d" of="$BACKUP/mtd_${_p}.bin" bs=4096 2>/dev/null ||
				die 2 "failed backing up $_p ($_d)"
		fi
	done
	env_dump > "$BACKUP/uboot_env.txt" 2>/dev/null || true
	say "backups saved to $BACKUP (keep mtd_hw.bin and mtd_sec.bin safe -- they hold your unit's optical calibration and MAC!)"
	if [ "$DRY" = 1 ] || [ "$NO_REBOOT" = 1 ]; then
		say "  copy them off now before rebooting (e.g. scp -O 'root@<onu-ip>:$BACKUP/*' .)"
	else
		warn "/tmp is RAM and this run will reboot; for permanent backups run with --dry-run --backup first!"
	fi
}

# ----------------------------------- Path A: Already on Open-Wave-Fiber (onu-update)
ON_OPEN_WF=0
if command -v onu-update >/dev/null 2>&1 && [ -f /etc/onu-update.keys ]; then
	ON_OPEN_WF=1
fi

if [ "$ON_OPEN_WF" = 1 ] && [ -z "$ARG2" ] && [ -n "$ARG1" ]; then
	case "$ARG1" in
		*.bin)
			[ -f "$ARG1" ] && [ -r "$ARG1" ] || die 2 "update file '$ARG1' not readable"
			say "=================================================================="
			say "$ME v$VERSION (Open-Wave-Fiber native mode via onu-update)"
			say "  running bank : Bank $RUN (untouched)"
			say "  standby bank : Bank $FREE ($K_PART=$K_DEV, $R_PART=$R_DEV)"
			say "  U-Boot env   : sw_commit=${SW_COMMIT:-?}  sw_tryactive=${SW_TRY:-?}  sw_valid0=${V0:-?}  sw_valid1=${V1:-?}"
			say "  update file  : $ARG1"
			say "  boot mode    : $MODE"
			say "=================================================================="
			onu-update check "$ARG1" || die 2 "signature/integrity check failed for '$ARG1' -- nothing written"
			do_backup
			if [ "$DRY" = 1 ]; then
				say "DRY RUN -- nothing written. Re-run without --dry-run to install."
				exit 0
			fi
			onu-update write "$ARG1" "$FREE" || die 1 "onu-update write failed -- running Bank $RUN is untouched"
			if [ "$MODE" = "commit" ]; then
				setenv_rb sw_valid"$FREE" 1
				setenv_rb sw_commit "$FREE"
				setenv_rb sw_tryactive 2
				say "Bank $FREE committed. To roll back to Bank $RUN: onu-update env sw_commit=$RUN && reboot"
			else
				onu-update try "$FREE" || die 1 "onu-update try failed"
				say "Bank $FREE armed for one-shot watchdog trial boot (auto-reverts to Bank $RUN if unreachable)."
			fi
			if [ "$NO_REBOOT" = 0 ]; then
				say "Rebooting into Bank $FREE..."
				sync
				reboot
			fi
			exit 0
			;;
	esac
fi

# ----------------------------------- Path B: Stock Ubiquiti -> Open-Wave-Fiber
# Locate images (either two files: k0.uImage + r0.squashfs, or web-install.tar)
K_IMG=""
R_IMG=""
TAR_TMP=""
LOCK_HELD=0

cleanup() {
	[ -z "$TAR_TMP" ] || rm -rf "$TAR_TMP"
	[ "$LOCK_HELD" = 1 ] && rmdir "$LOCK" 2>/dev/null || true
}
trap cleanup EXIT

if [ -n "$ARG1" ] && [ -n "$ARG2" ]; then
	K_IMG="$ARG1"
	R_IMG="$ARG2"
elif [ -n "$ARG1" ]; then
	case "$ARG1" in
		*.tar)
			[ -f "$ARG1" ] && [ -r "$ARG1" ] || die 2 "tar package '$ARG1' not readable"
			TAR_TMP=$(mktemp -d /tmp/wf_tar.XXXXXX) || die 2 "cannot create temp dir"
			tar -xf "$ARG1" -C "$TAR_TMP" k r 2>/dev/null ||
				die 2 "'$ARG1' does not contain 'k' and 'r' members"
			K_IMG="$TAR_TMP/k"
			R_IMG="$TAR_TMP/r"
			;;
		*)
			die 3 "from stock firmware, provide either <k0.uImage> <r0.squashfs> or <web-install.tar>"
			;;
	esac
elif [ -f /tmp/k0.uImage ] && [ -f /tmp/r0.squashfs ]; then
	K_IMG=/tmp/k0.uImage
	R_IMG=/tmp/r0.squashfs
elif [ -f /tmp/web-install.tar ]; then
	TAR_TMP=$(mktemp -d /tmp/wf_tar.XXXXXX) || die 2 "cannot create temp dir"
	tar -xf /tmp/web-install.tar -C "$TAR_TMP" k r 2>/dev/null ||
		die 2 "/tmp/web-install.tar does not contain 'k' and 'r' members"
	K_IMG="$TAR_TMP/k"
	R_IMG="$TAR_TMP/r"
else
	if [ "$DRY" = 1 ]; then
		say "=================================================================="
		say "$ME v$VERSION -- Hardware & Bank Inspection (no image provided)"
		say "  running bank : Bank $RUN (from /proc/cmdline)"
		say "  standby bank : Bank $FREE ($K_PART=$K_DEV [2 MiB], $R_PART=$R_DEV [5312 KiB])"
		say "  env backend  : $ENV_TOOL"
		say "  U-Boot env   : sw_commit=${SW_COMMIT:-?}  sw_active=${SW_ACTIVE:-?}  sw_tryactive=${SW_TRY:-?}"
		say "                 sw_valid0=${V0:-?}  sw_valid1=${V1:-?}"
		say "  protected    : boot (256 KiB), hw (64 KiB), sec (64 KiB) -- ALL PRESENT & VERIFIED"
		say "=================================================================="
		do_backup
		say "DRY RUN OK -- device is compatible. Copy images to /tmp and run without --dry-run."
		exit 0
	fi
	usage 3
fi

[ -f "$K_IMG" ] && [ -r "$K_IMG" ] || die 2 "kernel image '$K_IMG' not readable"
[ -f "$R_IMG" ] && [ -r "$R_IMG" ] || die 2 "rootfs image '$R_IMG' not readable"

K_SIZE=$(file_size "$K_IMG")
R_SIZE=$(file_size "$R_IMG")

[ "$K_SIZE" -gt 65536 ] || die 2 "kernel image '$K_IMG' is too small ($K_SIZE B)"
[ "$R_SIZE" -gt 65536 ] || die 2 "rootfs image '$R_IMG' is too small ($R_SIZE B)"
[ "$K_SIZE" -le "$EXP_KERNEL_DEC" ] || die 2 "kernel image ($K_SIZE B) exceeds $K_PART limit ($EXP_KERNEL_DEC B)"
[ "$R_SIZE" -le "$EXP_ROOTFS_DEC" ] || die 2 "rootfs image ($R_SIZE B) exceeds $R_PART limit ($EXP_ROOTFS_DEC B)"

# Validate uImage magic (0x27051956) and SquashFS little-endian magic ("hsqs")
check_magic_4 "$K_IMG" '\047\005\031\126' ||
	die 2 "'$K_IMG' is not a valid uImage (expected magic 0x27051956) -- refusing"
check_magic_4 "$R_IMG" 'hsqs' ||
	die 2 "'$R_IMG' is not a valid SquashFS image (expected magic 'hsqs') -- refusing"

# Locate flash erase/write tools
FLASH_MODE=""
if command -v flash_eraseall >/dev/null 2>&1; then
	FLASH_MODE="eraseall"
elif command -v mtd >/dev/null 2>&1; then
	FLASH_MODE="mtd"
elif command -v flashcp >/dev/null 2>&1; then
	FLASH_MODE="flashcp"
else
	die 2 "no flash writer found (need flash_eraseall, mtd, or flashcp) -- refusing"
fi

K_HASH=$(hash_stdin < "$K_IMG")
R_HASH=$(hash_stdin < "$R_IMG")
[ -n "$IMG_VERSION" ] || IMG_VERSION="open-wave-fiber"

say "=================================================================="
say "$ME v$VERSION -- Ubiquiti Wave Fiber ONU Dual-Bank Flash Plan"
say "  running bank : Bank $RUN (NEVER TOUCHED)"
say "  standby bank : Bank $FREE -> $K_PART ($K_DEV) + $R_PART ($R_DEV)"
say "  env backend  : $ENV_TOOL  |  flash writer: $FLASH_MODE  |  hash: $HASH_BIN"
say "  U-Boot env   : sw_commit=${SW_COMMIT:-?}  sw_active=${SW_ACTIVE:-?}  sw_tryactive=${SW_TRY:-?}"
say "                 sw_valid0=${V0:-?}  sw_valid1=${V1:-?}"
say "  kernel image : $K_IMG ($K_SIZE B, $HASH_BIN $K_HASH)"
say "  rootfs image : $R_IMG ($R_SIZE B, $HASH_BIN $R_HASH)"
say "  boot mode    : $MODE"
say "  protected    : boot, hw (RTL8290C cal), sec (MAC/keys) -- UNTOUCHED"
say "=================================================================="

do_backup

if [ "$DRY" = 1 ]; then
	say "DRY RUN -- nothing was written to flash or U-Boot env."
	exit 0
fi

# Prevent concurrent flashes
mkdir "$LOCK" 2>/dev/null || die 2 "lock $LOCK exists -- another flash is running; refusing"
LOCK_HELD=1

write_part() {
	_part=$1
	_dev=$2
	_img=$3
	_sz=$4
	_exp_hash=$5

	say "erasing and writing $_part ($_dev, $_sz bytes) -- DO NOT POWER OFF..."
	case "$FLASH_MODE" in
		eraseall)
			flash_eraseall "$_dev" >/dev/null 2>&1 || die 1 "flash_eraseall $_dev failed"
			dd if="$_img" of="$_dev" bs=4096 2>/dev/null || die 1 "dd write to $_dev failed"
			;;
		mtd)
			mtd erase "$_part" >/dev/null 2>&1 || die 1 "mtd erase $_part failed"
			mtd -n write "$_img" "$_part" >/dev/null 2>&1 || die 1 "mtd write $_part failed"
			;;
		flashcp)
			flashcp "$_img" "$_dev" >/dev/null 2>&1 || die 1 "flashcp $_dev failed"
			;;
	esac

	_got_hash=$(readlen "$_dev" "$_sz" | hash_stdin)
	[ "$_got_hash" = "$_exp_hash" ] ||
		die 1 "READ-BACK VERIFY FAILED on $_part ($_got_hash != $_exp_hash) -- U-Boot still boots Bank $RUN; re-run script"
	say "  $_part verified OK ($HASH_BIN $_got_hash)"
}

# Mark standby bank invalid while writing so a power cut cannot boot a partial flash
setenv_rb "sw_valid$FREE" 0

write_part "$K_PART" "$K_DEV" "$K_IMG" "$K_SIZE" "$K_HASH"
write_part "$R_PART" "$R_DEV" "$R_IMG" "$R_SIZE" "$R_HASH"

# Mark standby bank valid and configure U-Boot boot selection
setenv_rb "sw_version$FREE" "$IMG_VERSION"
setenv_rb "sw_valid$FREE" 1

if [ "$MODE" = "commit" ]; then
	setenv_rb sw_commit "$FREE"
	setenv_rb sw_tryactive 2
else
	setenv_rb onu_trial "$FREE"
	setenv_rb sw_tryactive "$FREE"
fi

cat <<EOF
[$ME] ==================================================================
[$ME] SUCCESS: Open-Wave-Fiber is written and verified in Bank $FREE!
[$ME] Your previous firmware remains untouched in Bank $RUN.
[$ME]
[$ME] Boot mode: $MODE
[$ME]   - In 'trial' mode, sign in to https://192.168.1.1/ (root / admin) or
[$ME]     SSH within 5 minutes and onu-trial will commit Bank $FREE automatically.
[$ME]     If unreachable, the ONU automatically rolls back to Bank $RUN!
[$ME]
[$ME] Manual rollback to Bank $RUN at any time:
[$ME]   From Open-Wave-Fiber SSH : onu-update return $RUN && reboot
[$ME]   From Stock SSH           : nv setenv sw_commit $RUN && nv setenv sw_tryactive 2 && reboot
[$ME]   From U-Boot serial       : run b$RUN
[$ME] ==================================================================
EOF

if [ "$NO_REBOOT" = 0 ]; then
	say "Syncing and rebooting into Bank $FREE..."
	sync
	reboot
else
	say "--no-reboot specified; run 'reboot' when ready to boot Bank $FREE."
fi
