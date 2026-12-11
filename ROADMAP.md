# ReefOS Development Roadmap (`open-wave-fiber-onu-fw`)

A living engineering roadmap for **ReefOS** on the **Ubiquiti Wave Fiber ONU** (`UF-Wave-ONU`, Realtek RTL9601D + RTL8221B 2.5GbE + RTL8290C BOSA) and future RTL9601D GPON targets.

```mermaid
flowchart LR
    A["v1.7.0 Baseline<br/>(Live-Fiber Verified)"] --> B["v1.7.x<br/>Hardening & mtdoops"]
    B --> C["v1.8.x – v1.9.x<br/>Multi-OLT, HGU & Telemetry"]
    C --> D["v2.0.0+<br/>Multi-Board SFP & Beyond"]
```

---

## Current Baseline — `v1.7.0` (Shipped & Live-Fiber Verified)

- **Core Platform:** Linux 6.18.64 LTS, zero proprietary blobs, strict Lexra `isa-gate`, Ed25519-signed dual-bank A/B updates, watchdog trial-boot auto-commit.
- **Hardware Drivers:** Open-source GPL-2.0 `rtl8290c` BOSA driver with per-unit `hw` calibration safety guards, RTL8221B 2.5GbE LAN, `ubnt-ledmon`, `ubnt-btnmon`.
- **Operating Modes:** Transparent **L2 Bridge (SFU / PPTP Ethernet UNI)** is **verified live** with hardware switch offload; **Router / HGU mode** (VEIP, PPPoE/IPoE, DHCP, NAT, Firewall) is implemented from upstream BuchOS and awaiting field testing.
- **Operations & Diagnostics:** OLT Identity Presets with automatic active-preset detection, zero-reboot **Copy Running Bank to Standby Bank**, 1:1 full 16 MiB SPI NOR backup, event-driven **Last O5 Drop** black-box recorder, consolidated **Quick (`.txt`) + Full (`.json`)** diagnostics with opt-in sensitive data toggle.
- **Integrations:** True Dark/Light/System Web UI (EN/ES/PL), AI Agent Bearer Token API, Prometheus `/api/metrics`, Network Optimizer relay.
- **Proven Reliability:** **43+ hours** combined live-fiber runtime on a production Huawei (`HWTC`) OLT (`v1.0.0 → v1.7.0`), **70+ GB** forwarded, **0 unplanned O5 drops**, **0 GPON alarms**, **8,000+ OMCI messages (`0` rejected)**.

---

## Phase 1 — `v1.7.x`: Hardening, Persistence & Upstream Sharing

Focus: Close remaining reliability and diagnostic gaps without destabilizing the proven GPON/OMCI data plane.

| Priority | Item | Goal / Technical Scope |
| :--- | :--- | :--- |
| **P1** | **Enable `mtdoops` Crash Persistence** | Enable `CONFIG_MTD_OOPS=y` wired to the existing 448 KiB `oops` SPI NOR partition (`mtdoops.record_size=4096 mtdoops.mtddev=oops` is already passed by U-Boot). Replaces DRAM `ramoops` (which the Wave Fiber preloader wipes on reset) and surfaces kernel panic logs in **System → Device** and `onu-diag`. |
| **P1** | **Security & Dependency Hygiene** | Resolve open Dependabot alerts (e.g., `#6`), audit `pond/web` npm lockfile, and keep GitHub CodeQL + `WaveFiber CI` green. |
| **P2** | **Last O5 Drop Flash-Safe History** | Optional rate-limited persistence of the last 3–5 O5 drop summaries (cause, timestamp, final RX/TX dBm) so sudden power-loss or overnight disconnects remain visible after reboot without wearing SPI NOR. |
| **P2** | **Upstream & Community PRs** | Contribute clean, self-contained patches back to upstream **BuchOS** (`saquili/open-dfp-34x-2c`) and **odi-oss** (`AndreZiviani/odi-oss`) — e.g., OLT Identity Presets, zero-reboot Bank Copy, O5-drop black-box, sanitized `onu-diag`, and `rtl8290c` calibration guards. |
| **P3** | **README & Release Docs Refresh** | Refresh Web UI screenshots for `v1.7.0` (OLT Identity Presets, Maintenance diagnostics, Last O5 Drop card). |

---

## Phase 2 — `v1.8.x – v1.9.x`: Multi-OLT Interop, HGU Validation & Observability

Focus: Broaden OLT compatibility beyond Huawei (`HWTC`), validate Router/HGU mode on real hardware, and add lightweight historical visibility.

| Priority | Item | Goal / Technical Scope |
| :--- | :--- | :--- |
| **P1** | **Multi-OLT Community Verification** | Promote `Template` presets (**ZTE `F601`**, **Nokia `G-010G-A`**, **FiberHome `AN5506-01-A`**) to `Verified` via community field tests; validate IPTV multicast and `Change_Power_Level` modes. |
| **P1** | **Router / HGU Mode Testing & Benchmarking** | Field-test **VEIP (`ME 329`)**, **PPPoE/IPoE WAN**, **DHCP**, **NAT**, **IPv6**, and **Firewall** on the Wave Fiber ONU, and benchmark real-world software routing/NAT throughput ceiling on the single-core 600 MHz Lexra LX5281 CPU before marking HGU mode verified. |
| **P2** | **24h In-RAM Optics & Error Sparklines** | Lightweight fixed-size ring buffer in `pond` (~15–30 KiB RAM) tracking RX/TX dBm, BOSA/SoC temperature, and BIP/FEC deltas over 24h — rendered as compact charts in **Switch → Fiber** and exposed via `/api/get/*` for AI agents and Network Optimizer. |
| **P2** | **Event Alerting (Syslog / Webhook)** | Optional remote syslog forwarding and/or webhook notifications for critical events: O5 drop, optical RX power below threshold (`< -25 dBm`), high BOSA temperature, or trial-boot rollback. |
| **P3** | **Automated Web & API Regression CI** | Add headless `pond/web` build + TypeScript strict checks + mock-API contract tests to `wavefiber-ci.yml` so UI regressions are caught before flashing hardware. |

---

## Phase 3 — `v2.0.0+`: Multi-Board Expansion & Long-Term Platform

Focus: Evolve ReefOS from a single-board port into a unified open-source RTL9601D GPON firmware family.

| Priority | Item | Goal / Technical Scope |
| :--- | :--- | :--- |
| **P1** | **RTL9601D SFP Stick Port (ODI / Luleey)** | Bring ReefOS (UI, OLT presets, diagnostics, dual-bank tooling) to **ODI DFP-34X-2C2 / Luleey LL-XS2510** sticks (`Semtech GN25L95` BOSA, 8 MiB SPI NOR / 32 MiB RAM), collaborating with upstream **BuchOS** & **odi-oss** and cleanly separating board profiles (`ubnt_wave_fiber_onu` vs. `odi_dfp_34x_2c2`). |
| **P2** | **Advanced L2 / VLAN & QoS Controls** | Expose optional advanced switch/VLAN translation inspection, GEM/T-CONT queue visualization, and CoS/DSCP diagnostics for power users and lab setups. |
| **P2** | **Linux LTS Kernel Maintenance** | Track Linux 6.18.x LTS security/stability updates (and plan smooth forward-porting to the next LTS), keeping `checkpatch --strict` and upstreamability intact for `rtl8290c` and RTL9601D drivers. |
| **P3** | **Community Hardware & OLT Matrix** | Maintain a structured compatibility table (hardware revisions, BOSA chips, OLT vendors, OMCI profiles, known working presets) driven by sanitized `onu-diag` reports. |

---

## Guiding Principles (Non-Negotiable)

1. **Zero Proprietary Blobs:** Every binary, library, and kernel module remains 100% open-source and rebuildable from source.
2. **Laser & Hardware Safety First:** Never touch read-only `boot`, `hw`, or `sec` partitions; always validate calibration data before enabling TX laser bias.
3. **Never Brick a Live ONU:** All upgrades default to standby-bank flashing with Ed25519 verification and 5-minute watchdog trial-boot rollback.
4. **Honest Support Status:** Clearly distinguish **Live-Verified** features from **Implemented (Untested)** features inherited from upstream.
5. **Privacy by Default:** Diagnostics and public exports strip GPON serial numbers, PLOAM/LOID passwords, MACs, IPs, and API tokens unless explicitly opted in.
