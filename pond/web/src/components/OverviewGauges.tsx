// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 ReefOS Contributors

/*
 * Lightweight SVG visualisations for the Overview page:
 *  - OpticalRangeBar: live RX power marker on the ITU-T G.984 (-28..-8 dBm) window
 *  - ArcGauge: compact 220-degree radial gauge for CPU, SoC/BOSA temps, and RAM
 *  - FlashMap: proportional 16 MB SPI NOR MTD partition map highlighting the running bank
 */

import { Link } from "@tanstack/react-router";
import type { Banks, Firmware } from "../api/types";
import { useI18n } from "../i18n";
import { bytes } from "../lib/format";
import { LIGHT_TONE, type LightQuality, RX_MAX_DBM, RX_MIN_DBM, RX_WEAK_DBM, type Tone } from "../lib/state";

const TONE_COLOR: Record<Tone, string> = {
  good: "var(--color-success)",
  warn: "var(--color-warning)",
  bad: "var(--color-error)",
  info: "var(--color-info)",
  neutral: "var(--color-base-content)",
};

/** Visual optical RX power bar spanning -32 dBm to -4 dBm with the ITU-T safe window highlighted. */
export function OpticalRangeBar({
  rxDbm,
  quality,
}: {
  rxDbm: number | null;
  quality: LightQuality;
}) {
  const MIN = -32;
  const MAX = -4;
  const span = MAX - MIN;
  const pct = (v: number) => Math.max(0, Math.min(100, ((v - MIN) / span) * 100));

  const weakStart = pct(RX_MIN_DBM);
  const goodStart = pct(RX_WEAK_DBM);
  const goodEnd = pct(RX_MAX_DBM);
  const marker = rxDbm != null ? pct(rxDbm) : null;
  const tone = LIGHT_TONE[quality];

  return (
    <div className="mt-1.5 space-y-1">
      <div className="relative h-2 w-full overflow-hidden rounded-full bg-base-300">
        {/* Weak zone (-28 .. -25 dBm) */}
        <div
          className="absolute inset-y-0 bg-warning/45"
          style={{ left: `${weakStart}%`, width: `${goodStart - weakStart}%` }}
        />
        {/* Optimal zone (-25 .. -8 dBm) */}
        <div
          className="absolute inset-y-0 bg-success/55"
          style={{ left: `${goodStart}%`, width: `${goodEnd - goodStart}%` }}
        />
        {/* Overload zone (> -8 dBm) */}
        <div
          className="absolute inset-y-0 bg-warning/50"
          style={{ left: `${goodEnd}%`, width: `${100 - goodEnd}%` }}
        />
        {/* Live RX power marker */}
        {marker != null && (
          <div
            className="absolute top-1/2 size-3 -translate-x-1/2 -translate-y-1/2 rounded-full border-2 border-base-100 shadow-sm transition-[left] duration-500"
            style={{ left: `${marker}%`, backgroundColor: TONE_COLOR[tone] }}
          />
        )}
      </div>
      <div className="flex justify-between text-[10.5px] font-medium text-base-content/75 tabular">
        <span>−28 dBm</span>
        <span>−18 dBm</span>
        <span>−8 dBm</span>
      </div>
    </div>
  );
}

/** Compact 220-degree SVG arc gauge with a centered tabular readout. */
export function ArcGauge({
  label,
  valueText,
  unit,
  sublabel,
  share,
  tone,
  minLabel,
  maxLabel,
}: {
  label: string;
  valueText: string;
  unit?: string;
  sublabel?: string;
  share: number | null;
  tone: Tone;
  minLabel: string;
  maxLabel: string;
}) {
  const clamped = Math.max(0, Math.min(1, share ?? 0));
  const r = 46;
  const cx = 64;
  const cy = 62;
  const startAngle = 160;
  const sweep = 220;
  const rad = (deg: number) => (deg * Math.PI) / 180;
  const pt = (deg: number) => ({
    x: cx + r * Math.cos(rad(deg)),
    y: cy + r * Math.sin(rad(deg)),
  });

  const arcPath = (a0: number, a1: number) => {
    const p0 = pt(a0);
    const p1 = pt(a1);
    const large = a1 - a0 > 180 ? 1 : 0;
    return `M ${p0.x.toFixed(2)} ${p0.y.toFixed(2)} A ${r} ${r} 0 ${large} 1 ${p1.x.toFixed(2)} ${p1.y.toFixed(2)}`;
  };

  const trackPath = arcPath(startAngle, startAngle + sweep);
  const fillAngle = startAngle + Math.max(2, sweep * clamped);
  const valuePath = share != null ? arcPath(startAngle, fillAngle) : null;

  return (
    <div className="flex flex-col items-center rounded-xl border border-base-300 bg-base-200/45 px-3 py-2.5">
      <span className="text-xs font-semibold text-base-content/85">{label}</span>
      <svg viewBox="0 0 128 106" className="h-24 w-28 select-none" aria-hidden="true">
        <path
          d={trackPath}
          fill="none"
          stroke="var(--color-base-300)"
          strokeWidth={8}
          strokeLinecap="round"
        />
        {valuePath && (
          <path
            d={valuePath}
            fill="none"
            stroke={TONE_COLOR[tone]}
            strokeWidth={8}
            strokeLinecap="round"
            className="transition-all duration-500"
          />
        )}
        <text
          x={cx}
          y={cy + 4}
          textAnchor="middle"
          className="tabular fill-current text-[20px] font-bold"
        >
          {valueText}
        </text>
        {unit && (
          <text
            x={cx}
            y={cy + 20}
            textAnchor="middle"
            className="fill-current text-[11px] font-medium opacity-80"
          >
            {unit}
          </text>
        )}
        <text x={18} y={100} className="tabular fill-current text-[10px] font-medium opacity-75">
          {minLabel}
        </text>
        <text
          x={110}
          y={100}
          textAnchor="end"
          className="tabular fill-current text-[10px] font-medium opacity-75"
        >
          {maxLabel}
        </text>
      </svg>
      {sublabel && <span className="text-[11px] font-medium text-base-content/75">{sublabel}</span>}
    </div>
  );
}

function partColor(name: string, runningBank: number | null): string {
  if (name === "k0" || name === "r0") {
    return runningBank === 0 ? "bg-success/80 text-success-content" : "bg-info/45 text-base-content";
  }
  if (name === "k1" || name === "r1") {
    return runningBank === 1 ? "bg-success/80 text-success-content" : "bg-info/45 text-base-content";
  }
  if (name === "boot") return "bg-base-content/25 text-base-content";
  if (name === "config" || name === "hw" || name === "sec") return "bg-warning/50 text-base-content";
  if (name === "oops" || name === "rr") return "bg-secondary/45 text-base-content";
  return "bg-base-300 text-base-content/80";
}

/** Proportional 16 MB SPI NOR MTD flash partition bar. */
export function FlashMap({
  banks,
  firmware,
}: {
  banks: Banks | undefined;
  firmware: Firmware | undefined;
}) {
  const { t, lang } = useI18n();
  const parts = banks?.partitions ?? [];
  if (parts.length === 0) return null;

  const total = parts.reduce((sum, p) => sum + p.size_b, 0) || 1;
  const running = firmware?.running ?? banks?.selection?.active_bank ?? null;

  return (
    <div className="space-y-2">
      <div className="flex flex-wrap items-baseline justify-between gap-2 text-xs">
        <span className="font-medium text-base-content/80">
          {t("hardware.flashMapTitle")} ({bytes(total, lang)})
        </span>
        <Link to="/system/software" className="text-primary hover:underline">
          {running === 0
            ? "System A"
            : running === 1
              ? "System B"
              : t("nav.software")}{" "}
          · {t("hardware.flashManage")} →
        </Link>
      </div>
      <div className="flex h-8 w-full overflow-hidden rounded-lg border border-base-300 bg-base-200">
        {parts.map((p) => {
          const widthPct = (p.size_b / total) * 100;
          const showName = widthPct >= 6;
          return (
            <div
              key={`${p.mtd}-${p.name}`}
              title={`mtd${p.mtd} · ${p.name} · ${bytes(p.size_b, lang)}${p.writable ? "" : " (ro)"}`}
              className={`flex items-center justify-center border-r border-base-100/50 text-[11px] font-medium last:border-r-0 ${partColor(p.name, running)}`}
              style={{ width: `${Math.max(widthPct, 1.2)}%` }}
            >
              {showName ? p.name : ""}
            </div>
          );
        })}
      </div>
      <div className="flex flex-wrap gap-x-4 gap-y-1 text-[11px] font-medium text-base-content/80">
        <span className="inline-flex items-center gap-1.5">
          <span className="inline-block size-2.5 rounded-sm bg-success/80" />
          {t("hardware.flashActive")} ({running === 0 ? "k0/r0 · System A" : "k1/r1 · System B"})
        </span>
        <span className="inline-flex items-center gap-1.5">
          <span className="inline-block size-2.5 rounded-sm bg-info/45" />
          {t("hardware.flashStandby")} ({running === 0 ? "k1/r1 · System B" : "k0/r0 · System A"})
        </span>
        <span className="inline-flex items-center gap-1.5">
          <span className="inline-block size-2.5 rounded-sm bg-warning/50" />
          config / hw / sec
        </span>
        <span className="inline-flex items-center gap-1.5">
          <span className="inline-block size-2.5 rounded-sm bg-secondary/45" />
          oops / rr
        </span>
      </div>
    </div>
  );
}
