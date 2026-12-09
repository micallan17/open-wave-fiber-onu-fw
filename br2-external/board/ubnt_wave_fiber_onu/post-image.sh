#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# SPDX-FileCopyrightText: 2026 Allan & Contributors
#
# Post-image wrapper for the Ubiquiti Wave Fiber ONU: sets the board compatible
# string and 16 MiB bank partition budgets, then delegates to the shared
# post-image script.

export BOARD_COMPAT="ubnt,wave-fiber-onu"
export MKWEB_KERNEL_PART=0x200000
export MKWEB_ROOTFS_PART=0x530000
export MKWEB_SHIPPED_KERNEL=0x200000
export MKWEB_SHIPPED_ROOTFS=0x530000

exec "$(dirname "$0")/../dfp-34x-2c3/post-image.sh" "$@"
