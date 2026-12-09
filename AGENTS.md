# AGENTS.md — Open-Wave-Fiber Engineering Guardrails

This repository builds **Open-Wave-Fiber**, a 100% open-source, zero-proprietary-blob Linux 6.18 LTS firmware for the **Ubiquiti Wave Fiber ONU** (`UF-Wave-ONU`), based on Paweł Phan's `open-dfp-34x-2c` (BuchOS).

Read these hardware invariants carefully before modifying kernel drivers, userspace daemons, build rules, or flashing instructions.

---

## 1. Target Hardware & Non-Negotiable Safety Boundaries

- **SoC:** Realtek RTL9601D (MIPS32r2 **Lexra RLX5281** core — no hardware unaligned load/store instructions!)
- **LAN PHY:** Realtek RTL8221B (2.5GbE on `eth0` / switch port 0)
- **Optical Transceiver:** Realtek RTL8290C ("Europa" BOSA, I2C `0x50` / `0x51`)
- **Flash:** 16 MiB SPI NOR (`boot`, `env`, `env2`, `config`, dual banks `k0/r0` + `k1/r1`, `hw`, `sec`, `data`)

### Flash Partition Policy
- **NEVER write to, erase, or modify** `boot`, `hw` (per-unit factory RTL8290C optical calibration `rtl8290c_dev0.data`), or `sec` (factory MAC/security).
- **Always flash updates to the standby bank** (`k0/r0` or `k1/r1`) and boot in **trial mode** (automatic watchdog rollback) before committing.
- **Never commit** private signing keys (`*.pem`) or unit-specific calibration files (`rtl8290c_dev0.data`) to Git.

---

## 2. Architecture & Driver Invariants

### Lexra RLX5281 ISA Gate
- Every MIPS userspace ELF object is audited by `tools/isa-gate/isa-gate` against the MIPS I integer + `ll`/`sc`/`sync` allowlist (blocking unsupported MIPS II/MIPS32 instructions such as `beql`, `teq`, and coprocessor opcodes that trap or misbehave on Lexra RLX5281).
- Keep `tools/isa-gate/isa-gate` at **0 findings with 0 exclusions**. Never add `--exclude` bypasses.

### 100% Open-Source / Zero-Blob Policy
- Do not add proprietary vendor binaries or legacy uClibc 0.9.33.2 libraries (`europacli`, `rtkbosa`, `librtk.so`, etc.).
- Per-unit optical calibration is loaded dynamically at boot from the unit's own read-only `hw` JFFS2 partition into `/sys/bus/i2c/devices/0-0050/calibration`.

### `rtl8290c.c` Kernel Driver Locking Rule
- Inside `rtl8290c_hwmon_read()` (or any `switch` statement), **NEVER** use `guard(rtl8290c)(rc)` inside a `case` label — jumping across `case` labels skips `__cleanup__` initialization and triggers a kernel panic on unlock. Always use **`scoped_guard(rtl8290c, rc)`** per branch.
- RTL8290C volatile A2h `0x00..0x27` SRAM does not hold SFF-8472 alarm thresholds; conservative ITU-T G.984.2 Class B+ limits are exposed directly via `hwmon` for OMCI `ME 263 (ANI-G)` policy checks.

### OMCI & Live-Traffic `pond` Invariants
- `omcid/target/hw_kernel.c`: Probe `rtl8290c` `hwmon` before falling back to `gn25l95`.
- `omcid/src/omci/test.c`: Accept both `select_test = 7` (ITU-T G.988) and `select_test = 0` (Huawei MA5600T/MA5800 OLTs) on `ME 263 (ANI-G)` optical tests.
- `pond/src/prov_netlink.c`: Keep `NL_DUMP_CAP_OTHER` at `>= 256 * 1024` so `/api/get/bridge` (MAC table & VLANs) does not fail with `-EFBIG` under large live ISP FDB tables.

---

## 3. Style, Line Endings & CI Requirements

- **UNIX LF (`\n`) only** across all kernel, C, shell, TypeScript, and YAML files — CRLF breaks `dtbs_check`, `tinyconfig`, and shell scripts on the ONU.
- All changes under `linux/` must pass `checkpatch.pl --strict`, `dt_binding_check` (`linux/Documentation/devicetree/bindings/net/realtek,rtl8290c.yaml`), `rtl9602c_defconfig`, and `tinyconfig`.
- On Windows checkouts, avoid `git add -A` (case-insensitive NTFS can flag phantom diffs in `linux/net/netfilter/`); always stage explicit file paths.

---

## 4. Common Build & Verification Commands

```bash
# Pond Web UI typecheck & production build
cd pond/web && ./node_modules/.bin/tsc --noEmit && ./node_modules/.bin/vite build

# omcid host unit tests
make -C omcid build/test_testresult build/test_optical build/test_alarm
./omcid/build/test_testresult && ./omcid/build/test_optical && ./omcid/build/test_alarm

# Full Wave Fiber ONU image build + ISA gate audit
make BOARD=ubnt_wave_fiber_onu
```
