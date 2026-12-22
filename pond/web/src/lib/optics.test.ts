// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 Allan & Contributors

import { describe, expect, it } from "vitest";
import { detectRxDip, eqdEstimate, GPON_DOWN_FEC_BPS } from "./optics";

describe("optics helpers", () => {
  it("computes FEC-adjusted GPON downstream rate (~2.33 Gbps)", () => {
    expect(GPON_DOWN_FEC_BPS / 1e9).toBeCloseTo(2.332, 2);
  });

  it("estimates fiber distance from EqD within a 20 km cell", () => {
    // 100 us EqD => ~9.79 km from OLT
    const est = eqdEstimate(100 * 1244.16);
    expect(est.us).toBeCloseTo(100, 1);
    expect(est.km).not.toBeNull();
    expect(est.km!).toBeCloseTo(9.79, 1);
  });

  it("omits distance estimate on extended-reach (>200 us) EqD", () => {
    const est = eqdEstimate(250 * 1244.16);
    expect(est.us).toBeCloseTo(250, 1);
    expect(est.km).toBeNull();
  });

  it("triggers Rx dip alert when live Rx drops >= 1.5 dB below 24h median", () => {
    const samples = [-18.2, -18.3, -18.1, -18.2, -18.4, -20.1];
    const dip = detectRxDip(samples, -20.1);
    expect(dip).not.toBeNull();
    expect(dip!.baselineDbm).toBeCloseTo(-18.25, 2);
    expect(dip!.dropDb).toBeCloseTo(1.85, 2);
  });

  it("does not trigger Rx dip alert with <3 samples or small variance", () => {
    expect(detectRxDip([-18.0, -21.0], -21.0)).toBeNull();
    expect(detectRxDip([-18.0, -18.2, -18.1, -18.9], -18.9)).toBeNull();
  });
});
