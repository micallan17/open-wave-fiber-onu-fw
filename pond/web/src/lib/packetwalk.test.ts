// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 Allan & Contributors

import { describe, expect, it } from "vitest";
import { traceVlan } from "./packetwalk";
import type { VlanPath } from "./vlans";

const SAMPLE_PATHS: VlanPath[] = [
  {
    vid: 4009,
    fibre: null,
    role: "management",
    host: "pvid",
    ends: true,
    gems: [],
  },
  {
    vid: 307,
    fibre: null,
    role: "bridged",
    host: "tagged",
    ends: false,
    gems: [397],
  },
];

describe("traceVlan", () => {
  it("traces untagged frame via PVID to management in SFU bridge mode", () => {
    const res = traceVlan("untagged", SAMPLE_PATHS, undefined);
    expect(res?.outcome).toBe("management");
    expect(res?.hostVid).toBe(4009);
  });

  it("traces untagged frame to HGU LAN when untagged LAN is configured", () => {
    const live = {
      settings: {
        lans: [{ id: 1, conn: "ipoe:1", name: "LAN", vlan: "", address: "192.168.10.1/24", dhcp: "on" }],
        ipoe: [{ id: 1, kind: "dhcp", vlan: "307", dev: "wan307", up: true }],
      },
    } as any;
    const res = traceVlan("untagged", SAMPLE_PATHS, live);
    expect(res?.outcome).toBe("lan");
    expect(res?.fibreVid).toBe(307);
    expect(res?.wanDev).toBe("wan307");
  });

  it("traces bridged VLAN transparently from host to fiber", () => {
    const res = traceVlan("307", SAMPLE_PATHS, undefined);
    expect(res?.outcome).toBe("bridged");
    expect(res?.hostTag).toBe("tagged");
    expect(res?.fibreTag).toBe("tagged");
    expect(res?.gems).toEqual([397]);
  });

  it("traces untagged frame via explicit SFP PVID on O1 when bridge matrix has no pvid tag", () => {
    const o1Paths: VlanPath[] = [
      { vid: 4009, fibre: null, role: "management", host: null, ends: true, gems: [] },
    ];
    const res = traceVlan("untagged", o1Paths, undefined, 4009);
    expect(res?.outcome).toBe("management");
    expect(res?.hostVid).toBe(4009);
  });

  it("marks unknown VLAN as dropped", () => {
    const res = traceVlan("999", SAMPLE_PATHS, undefined);
    expect(res?.outcome).toBe("dropped");
  });
});
