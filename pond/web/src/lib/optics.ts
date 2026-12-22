// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 Allan & Contributors

import { GPON_DOWN_BPS, GPON_UP_BPS } from "./state";

/** ITU-T G.984.3 downstream RS(255,239) FEC effective payload rate (bps). */
export const GPON_DOWN_FEC_BPS = (GPON_DOWN_BPS * 239) / 255;

/**
 * Convert GPON Equalization Delay (EqD, in upstream 1.24416 Gbps bit periods)
 * to microseconds and an approximate fiber distance (km) assuming the standard
 * 20 km ITU-T G.984.3 OLT virtual cell (round-trip ~9.794 us/km in SMF-28).
 * Returns km=null when eqd_us > 200 (extended-reach 40/60 km OLT cells).
 */
export function eqdEstimate(eqdBits: number): { us: number; km: number | null } {
  const us = eqdBits / (GPON_UP_BPS / 1e6);
  if (!Number.isFinite(us) || us <= 0) return { us: 0, km: null };
  if (us > 200) return { us, km: null };
  return { us, km: Math.max(0, 20 - us * 0.1021) };
}

export interface RxDipAlert {
  dropDb: number;
  baselineDbm: number;
  currentDbm: number;
}

/**
 * Detect a sustained optical Rx power dip (>= thresholdDb, default 1.5 dB)
 * compared to the median of the 24h in-RAM history buffer.
 * Requires at least 3 valid history samples to avoid startup noise.
 */
export function detectRxDip(
  rxDbmSamples: (number | null)[],
  liveRxDbm: number | null,
  thresholdDb = 1.5,
): RxDipAlert | null {
  const valid = rxDbmSamples.filter((v): v is number => v != null && Number.isFinite(v));
  if (valid.length < 3) return null;
  const currentDbm = liveRxDbm != null && Number.isFinite(liveRxDbm) ? liveRxDbm : valid[valid.length - 1]!;
  const sorted = [...valid].sort((a, b) => a - b);
  const mid = Math.floor(sorted.length / 2);
  const baselineDbm =
    sorted.length % 2 === 1 ? sorted[mid]! : (sorted[mid - 1]! + sorted[mid]!) / 2;
  const dropDb = baselineDbm - currentDbm;
  if (dropDb >= thresholdDb) {
    return { dropDb, baselineDbm, currentDbm };
  }
  return null;
}
