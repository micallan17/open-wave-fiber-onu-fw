// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 ReefOS Contributors

/*
 * OLT identity presets for Operator -> Identity.
 * Applying a preset only populates vendor/model/OMCC fields in the form for
 * review; it never touches Serial Number, PLOAM password, or LOID.
 */

export interface OltPreset {
  id: string;
  name: string;
  vendor: string;
  verified: boolean;
  values: {
    vendor_id: string;
    equipment_id: string;
    version: string;
    omcc_version: string;
    tm_option: string;
    sw_version0?: string;
    sw_version1?: string;
    pack_version?: string;
    vendor_product_code?: string;
    model?: string;
  };
}

export const OLT_PRESETS: readonly OltPreset[] = [
  {
    id: "huawei-hg8145v5",
    name: "Huawei HG8145V5",
    vendor: "HWTC",
    verified: true,
    values: {
      vendor_id: "HWTC",
      equipment_id: "HG8145V5",
      version: "26AD.A",
      omcc_version: "0x80",
      tm_option: "0",
      sw_version0: "V5R020C10S202",
      sw_version1: "V5R020C10S202",
    },
  },
  {
    id: "huawei-hg8010h",
    name: "Huawei HG8010H",
    vendor: "HWTC",
    verified: true,
    values: {
      vendor_id: "HWTC",
      equipment_id: "HG8010H",
      version: "467.A",
      omcc_version: "0x80",
      tm_option: "0",
      sw_version0: "V3R015C10S130",
      sw_version1: "V3R015C10S130",
    },
  },
  {
    id: "huawei-b650g",
    name: "Huawei B650G-8E8P3W",
    vendor: "HWTC",
    verified: false,
    values: {
      vendor_id: "HWTC",
      equipment_id: "B650G-8E8P3W",
      version: "1F50.E",
      omcc_version: "0xB0",
      tm_option: "0",
      sw_version0: "V5R022C00S300",
      sw_version1: "V5R022C00S300",
    },
  },
  {
    id: "ubnt-wave",
    name: "Ubiquiti UF-Wave-ONU",
    vendor: "UBNT",
    verified: true,
    values: {
      vendor_id: "UBNT",
      equipment_id: "UF-WAVE-ONU",
      version: "1.0",
      omcc_version: "0x80",
      tm_option: "0",
    },
  },
  {
    id: "ubnt-loco",
    name: "Ubiquiti UF-Loco",
    vendor: "UBNT",
    verified: true,
    values: {
      vendor_id: "UBNT",
      equipment_id: "UF-LOCO",
      version: "1.0",
      omcc_version: "0x80",
      tm_option: "0",
    },
  },
  {
    id: "zte-f601",
    name: "ZTE F601",
    vendor: "ZTEG",
    verified: false,
    values: {
      vendor_id: "ZTEG",
      equipment_id: "F601",
      version: "V6.0",
      omcc_version: "0x86",
      tm_option: "0",
      sw_version0: "V6.0.10P1N1",
      sw_version1: "V6.0.10P1N1",
    },
  },
  {
    id: "nokia-g010ga",
    name: "Nokia G-010G-A",
    vendor: "ALCL",
    verified: false,
    values: {
      vendor_id: "ALCL",
      equipment_id: "G-010G-A",
      version: "3FE46606AAAA",
      omcc_version: "0x86",
      tm_option: "0",
    },
  },
  {
    id: "fiberhome-an5506",
    name: "FiberHome AN5506-01-A",
    vendor: "FHTT",
    verified: false,
    values: {
      vendor_id: "FHTT",
      equipment_id: "AN5506-01-A",
      version: "RP2520",
      omcc_version: "0x86",
      tm_option: "0",
    },
  },
];

const VENDOR_LABELS: Record<string, string> = {
  HWTC: "Huawei (HWTC)",
  UBNT: "Ubiquiti (UBNT)",
  ZTEG: "ZTE (ZTEG)",
  ALCL: "Nokia / Alcatel (ALCL)",
  FHTT: "FiberHome (FHTT)",
};

export interface OltPresetGroup {
  vendor: string;
  label: string;
  presets: OltPreset[];
}

export function oltPresetGroups(): OltPresetGroup[] {
  const groups: OltPresetGroup[] = [];
  const byVendor = new Map<string, OltPresetGroup>();
  for (const preset of OLT_PRESETS) {
    let g = byVendor.get(preset.vendor);
    if (!g) {
      g = {
        vendor: preset.vendor,
        label: VENDOR_LABELS[preset.vendor] ?? preset.vendor,
        presets: [],
      };
      byVendor.set(preset.vendor, g);
      groups.push(g);
    }
    g.presets.push(preset);
  }
  return groups;
}
