# Security Policy

## Supported Versions

Security fixes and CVE updates are provided for the latest stable **ReefOS** release series:

| Version | Supported |
| :--- | :--- |
| `v1.1.x` | Yes |
| `v1.0.x` | Security backports (best-effort) |
| Pre-releases (`-rc*`) | No — upgrade to the latest release |

## Automated CVE Auditing

ReefOS inherits a 5-layer vulnerability scanner (`tools/vulns/vulns`, run weekly via `.github/workflows/vulns.yml`) covering:

1. **Linux 6.18 LTS kernel** (against `kernel.org` and the Linux `vulns.git` CVE feed)
2. **Buildroot target packages** (uClibc-ng, BusyBox, Dropbear SSH, etc., via `pkg-stats` + NVD)
3. **Mongoose HTTP/TLS server** (`pond/third_party/mongoose`)
4. **Buildroot LTS point releases** (`buildroot/VERSION`)
5. **Web UI dependencies** (`pond/web` `npm audit`)

Non-applicable CVEs are documented with rationale in `tools/vulns/accepted` and `tools/vulns/accepted-npm`.

## Reporting a Vulnerability

Please **do not** open a public GitHub issue for security vulnerabilities.

Instead, report privately via **GitHub Security Advisories** (**Security → Advisories → Report a vulnerability** on this repository). Include:

- Affected ReefOS version and hardware (`UF-Wave-ONU`)
- Steps to reproduce or proof of concept
- Potential impact (note whether access requires VLAN 4094 management LAN or is reachable from the GPON/WAN side)

Confirmed vulnerabilities will be patched, signed with the Ed25519 release key, and published as a new release so users can upgrade safely via dual-bank trial mode.
