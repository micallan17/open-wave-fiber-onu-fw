// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 ReefOS Contributors

/* Coral reef brand mark for ReefOS, rendered via CSS mask so it adapts to Light & OLED Dark themes. */

import reefIconUrl from "../assets/reef-logo.png";

export function ReefLogo({ className = "size-6" }: { className?: string }) {
  return (
    <span
      aria-hidden="true"
      className={`inline-block bg-current ${className}`}
      style={{
        maskImage: `url(${reefIconUrl})`,
        maskRepeat: "no-repeat",
        maskPosition: "center",
        maskSize: "contain",
        WebkitMaskImage: `url(${reefIconUrl})`,
        WebkitMaskRepeat: "no-repeat",
        WebkitMaskPosition: "center",
        WebkitMaskSize: "contain",
      }}
    />
  );
}
