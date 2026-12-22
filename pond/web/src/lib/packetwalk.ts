// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 Allan & Contributors

import type { Live } from "../api/types";
import { ipoes, sessions } from "./state";
import type { VlanPath } from "./vlans";

export type TraceOutcome = "bridged" | "wan" | "lan" | "management" | "dropped";

export interface TraceResult {
  query: string;
  untagged: boolean;
  hostVid: number | null;
  fibreVid: number | null;
  outcome: TraceOutcome;
  hostTag: "untagged" | "tagged" | "none";
  fibreTag: "untagged" | "tagged" | "none";
  detail: string;
  wanDev?: string;
  lanAddr?: string;
  gems: number[];
}

/**
 * Trace how a frame entering/leaving the host port (untagged or with a given
 * VLAN ID) traverses the ONU based on live settings and the switch VLAN matrix.
 */
export function traceVlan(
  rawQuery: string,
  paths: VlanPath[],
  live: Live | undefined,
  pvidOverride?: number | null,
): TraceResult | null {
  const q = rawQuery.trim().toLowerCase();
  if (!q) return null;

  const isUntagged = q === "untagged" || q === "u" || q === "0";
  const parsedVid = isUntagged ? null : Number(q);
  if (!isUntagged && (!Number.isInteger(parsedVid) || parsedVid! < 1 || parsedVid! > 4094)) {
    return null;
  }

  const bridgePvidPath = paths.find((p) => p.host === "pvid");
  const pvid = pvidOverride ?? bridgePvidPath?.vid ?? null;
  const pvidPath = bridgePvidPath ?? (pvid != null ? paths.find((p) => p.vid === pvid) : undefined);
  const lans = live?.settings?.lans ?? [];
  const untaggedLan = lans.find((l) => !l.vlan);
  const wanList = [...ipoes(live), ...sessions(live)];

  if (isUntagged) {
    // Untagged HGU LAN on eth0 (Router mode)
    if (untaggedLan) {
      const wan = wanList[0];
      const wanVid = wan?.vlan ? Number(wan.vlan) : null;
      return {
        query: "untagged",
        untagged: true,
        hostVid: null,
        fibreVid: Number.isFinite(wanVid) ? wanVid : null,
        outcome: "lan",
        hostTag: "untagged",
        fibreTag: wanVid ? "tagged" : "untagged",
        detail: untaggedLan.address || "eth0",
        wanDev: wan?.dev ?? undefined,
        lanAddr: untaggedLan.address || undefined,
        gems: [],
      };
    }
    if (pvidPath) {
      const outcome: TraceOutcome =
        pvidPath.role === "management"
          ? "management"
          : pvidPath.role === "session"
            ? "wan"
            : pvidPath.role === "bridged"
              ? "bridged"
              : "dropped";
      return {
        query: "untagged",
        untagged: true,
        hostVid: pvidPath.vid,
        fibreVid: pvidPath.fibre ?? (outcome === "bridged" ? pvidPath.vid : null),
        outcome,
        hostTag: "untagged",
        fibreTag: outcome === "bridged" ? "tagged" : "none",
        detail: `PVID ${pvidPath.vid}`,
        gems: pvidPath.gems,
      };
    }
    return {
      query: "untagged",
      untagged: true,
      hostVid: pvid,
      fibreVid: null,
      outcome: "dropped",
      hostTag: "untagged",
      fibreTag: "none",
      detail: pvid != null ? `PVID ${pvid}` : "no PVID",
      gems: [],
    };
  }

  const vid = parsedVid!;
  const path = paths.find((p) => p.vid === vid || p.fibre === vid);
  if (path) {
    const outcome: TraceOutcome =
      path.role === "management"
        ? "management"
        : path.role === "session"
          ? "wan"
          : path.role === "handover"
            ? "lan"
            : path.role === "bridged"
              ? "bridged"
              : "dropped";
    const fibreVid = path.fibre ?? (outcome === "bridged" || outcome === "wan" ? path.vid : null);
    const matchedWan = wanList.find((w) => Number(w.vlan) === vid || Number(w.vlan) === fibreVid);
    return {
      query: String(vid),
      untagged: false,
      hostVid: path.vid,
      fibreVid,
      outcome,
      hostTag:
        path.host === "untagged" || path.host === "pvid"
          ? "untagged"
          : path.host === "tagged"
            ? "tagged"
            : "none",
      fibreTag: path.gems.length > 0 || outcome === "bridged" || outcome === "wan" ? "tagged" : "none",
      detail: matchedWan?.dev ?? `VLAN ${vid}`,
      wanDev: matchedWan?.dev ?? undefined,
      gems: path.gems,
    };
  }

  // Fallback: check configured IPoE/PPPoE WANs even when O1 (no OMCI paths yet)
  const matchedWan = wanList.find((w) => Number(w.vlan) === vid);
  if (matchedWan) {
    return {
      query: String(vid),
      untagged: false,
      hostVid: null,
      fibreVid: vid,
      outcome: "wan",
      hostTag: "none",
      fibreTag: "tagged",
      detail: matchedWan.dev || `VLAN ${vid}`,
      wanDev: matchedWan.dev || undefined,
      gems: [],
    };
  }

  return {
    query: String(vid),
    untagged: false,
    hostVid: vid,
    fibreVid: null,
    outcome: "dropped",
    hostTag: "tagged",
    fibreTag: "none",
    detail: `VLAN ${vid}`,
    gems: [],
  };
}
