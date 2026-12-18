// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 Allan & Contributors

/*
 * Operating Mode switcher (Bridge / SFU vs. Router / HGU) shown at the top of
 * Internet -> WAN. Reuses the existing ipoe, session, lan, and changes API
 * mutations so every switch stays inside onu-apply's 90-second trial-rollback.
 */

import { Check, ExternalLink, Network, Router, TriangleAlert } from "lucide-react";
import { useMemo, useState } from "react";
import {
  useChanges,
  useIpoeChange,
  useLanChange,
  useMgmt,
  useSessionChange,
} from "../../api/config";
import { useLive } from "../../api/live";
import { Field } from "../../components/Field";
import { Badge, Card } from "../../components/ui";
import { useI18n } from "../../i18n";
import { ip4, net4 } from "../../lib/ipv4";
import { lans } from "../../lib/state";
import { conns } from "./conns";
import { useServices } from "./shared";
import { VlanField, vlanOptions } from "./VlanField";

type WanKind = "dhcp" | "pppoe";

function fmtIp(n: number): string {
  return `${(n >>> 24) & 255}.${(n >>> 16) & 255}.${(n >>> 8) & 255}.${n & 255}`;
}

function suggestLanCidr(mgmtAddr: string | undefined): string {
  const m = mgmtAddr ? net4(mgmtAddr) : null;
  /* Prefer 192.168.100.1/24 (avoids common 192.168.1/2/3 subnets), then scan. */
  const candidates = [100, 250, 50, 10, ...Array.from({ length: 250 }, (_, i) => i + 4)];
  for (const n of candidates) {
    const first = ip4(`192.168.${n}.0`) ?? 0;
    const last = first + 255;
    if (!m || first > m.last || last < m.first) return `192.168.${n}.1/24`;
  }
  return "192.168.100.1/24";
}

function poolFor(cidr: string): { from: string; to: string } {
  const n = net4(cidr);
  if (!n || n.last - n.first < 4) return { from: "", to: "" };
  const gw = ip4(cidr.split("/")[0] ?? "") ?? n.first + 1;
  const start = Math.min(n.first + 10, n.last - 1);
  const from = start === gw ? Math.min(start + 1, n.last - 1) : start;
  const end = n.last - 1;
  const to = end === gw ? Math.max(end - 1, from) : end;
  return { from: fmtIp(from), to: fmtIp(to) };
}

async function retry<T>(fn: () => Promise<T>): Promise<T> {
  for (let i = 0; ; i++) {
    try {
      return await fn();
    } catch (e) {
      if (i >= 3) throw e;
      await new Promise((r) => setTimeout(r, 800));
    }
  }
}

export function ModeCard() {
  const { t } = useI18n();
  const { data: live } = useLive();
  const { list: services, ready } = useServices();
  const options = useMemo(() => vlanOptions(services), [services]);
  const list = conns(live);
  const allLans = lans(live);
  const mgmt = useMgmt().data;
  const mgmtNet = mgmt?.address ? net4(mgmt.address) : null;

  const isBridge = list.length === 0 && allLans.length === 0;
  const isRouter = list.length > 0 && allLans.length > 0;
  const untaggedLan = allLans.find((l) => l.vlan === "");

  const [setupOpen, setSetupOpen] = useState(false);
  const [wanKind, setWanKind] = useState<WanKind>("dhcp");
  const [vlan, setVlan] = useState("");
  const [pppUser, setPppUser] = useState("");
  const [pppPass, setPppPass] = useState("");
  const [lanAddr, setLanAddr] = useState("192.168.100.1/24");
  const [dhcp, setDhcp] = useState(true);
  const [wanMac, setWanMac] = useState("");
  const [err, setErr] = useState<string | null>(null);
  const [busy, setBusy] = useState(false);
  const [handoff, setHandoff] = useState<{ phase: "trial" | "done" | "bridge-trial"; ip: string } | null>(null);

  const ipoe = useIpoeChange();
  const session = useSessionChange();
  const lan = useLanChange();
  const changes = useChanges();

  const parsedLan = net4(lanAddr);
  const gwIp = lanAddr.split("/")[0]?.trim() ?? "";
  const gwNum = ip4(gwIp);
  const lanValid =
    parsedLan != null && gwNum != null && gwNum > parsedLan.first && gwNum < parsedLan.last;
  const mgmtOverlap =
    parsedLan != null &&
    mgmtNet != null &&
    parsedLan.first <= mgmtNet.last &&
    parsedLan.last >= mgmtNet.first;
  const vlanValid = vlan === "" || (/^\d+$/.test(vlan) && +vlan >= 1 && +vlan <= 4094);
  const pppValid = wanKind !== "pppoe" || (pppUser.trim() !== "" && pppPass !== "");
  const cleanMac = wanMac.trim().replace(/-/g, ":").toUpperCase();
  const macValid = cleanMac === "" || /^([0-9A-F]{2}:){5}[0-9A-F]{2}$/.test(cleanMac);
  const canSubmit = vlanValid && vlan !== "" && lanValid && !mgmtOverlap && pppValid && macValid && !busy;

  const enableRouter = async () => {
    setErr(null);
    setBusy(true);
    try {
      const connKey = wanKind === "pppoe" ? "pppoe:1" : "ipoe:1";
      if (wanKind === "pppoe") {
        await session.mutateAsync({
          ID: "1",
          USER: pppUser.trim(),
          SECRET: pppPass,
          VLAN: vlan,
          GEM: "auto",
          MAC: cleanMac,
          FAMILY: "both",
          PASS: "",
          HOST_VLAN: "",
        });
      } else {
        await ipoe.mutateAsync({
          ID: "1",
          KIND: "dhcp",
          VLAN: vlan,
          GEM: "auto",
          MAC: cleanMac,
          FAMILY: "both",
        });
      }
      const pool = poolFor(lanAddr);
      await retry(() => lan.mutateAsync({
        ID: "1",
        CONN: connKey,
        NAME: "HOME",
        VLAN: "",
        ADDRESS: lanAddr.trim(),
        DHCP: dhcp ? "on" : "off",
        POOL_FROM: dhcp ? pool.from : "",
        POOL_TO: dhcp ? pool.to : "",
        LEASE: "86400",
        IPV6: "on",
        IPV6_SUBNET: "0",
      }));
      setSetupOpen(false);
      setHandoff({ phase: "trial", ip: gwIp });
    } catch (e) {
      setErr(e instanceof Error ? (e.message || String(e)) : String(e));
    } finally {
      setBusy(false);
    }
  };

  const confirmTrial = async () => {
    setErr(null);
    setBusy(true);
    try {
      await changes.mutateAsync({ CONFIRM: "1" });
      setHandoff((h) => (h && h.phase === "trial" ? { ...h, phase: "done" } : null));
    } catch {
      /* On an untagged direct PC cable, PVID switches immediately on confirm,
       * which can drop the HTTP response right after the ONU commits. */
      setHandoff((h) => (h && h.phase === "trial" ? { ...h, phase: "done" } : null));
    } finally {
      setBusy(false);
    }
  };

  const switchToBridge = async () => {
    if (!window.confirm(t("internet.modeBridgeConfirm"))) return;
    setErr(null);
    setBusy(true);
    try {
      for (const l of allLans) await lan.mutateAsync({ ID: String(l.id), CONN: "" });
      for (const c of list) {
        if (c.kind === "pppoe")
          await retry(() => session.mutateAsync({ ID: String(c.x.id), USER: "" }));
        else await retry(() => ipoe.mutateAsync({ ID: String(c.x.id), KIND: "" }));
      }
      setHandoff({ phase: "bridge-trial", ip: "" });
      setSetupOpen(false);
    } catch (e) {
      setErr(e instanceof Error ? (e.message || String(e)) : String(e));
    } finally {
      setBusy(false);
    }
  };

  return (
    <Card title={t("internet.modeTitle")}>
      <p className="mb-3 text-xs text-base-content/70">{t("internet.modeHint")}</p>
      <div className="grid gap-3 md:grid-cols-2">
        <div
          className={`flex flex-col justify-between gap-3 rounded-box border p-3 ${
            isBridge ? "border-primary bg-primary/5" : "border-base-300"
          }`}
        >
          <div className="grid gap-1">
            <div className="flex items-center justify-between gap-2">
              <span className="flex items-center gap-2 font-semibold">
                <Network className="size-4" />
                {t("internet.modeBridge")}
              </span>
              {isBridge && <Badge tone="info">{t("internet.modeActive")}</Badge>}
            </div>
            <p className="text-xs text-base-content/70">{t("internet.modeBridgeHint")}</p>
          </div>
          {!isBridge && (
            <div>
              <button
                type="button"
                className="btn btn-sm"
                disabled={busy}
                onClick={switchToBridge}
              >
                {t("internet.modeUseBridge")}
              </button>
            </div>
          )}
        </div>

        <div
          className={`flex flex-col justify-between gap-3 rounded-box border p-3 ${
            isRouter ? "border-primary bg-primary/5" : "border-base-300"
          }`}
        >
          <div className="grid gap-1">
            <div className="flex items-center justify-between gap-2">
              <span className="flex items-center gap-2 font-semibold">
                <Router className="size-4" />
                {t("internet.modeRouter")}
              </span>
              {isRouter && <Badge tone="good">{t("internet.modeActive")}</Badge>}
            </div>
            <p className="text-xs text-base-content/70">
              {isRouter && untaggedLan
                ? t("internet.modeRouterRunning", {
                    ip: untaggedLan.address.split("/")[0] ?? "",
                  })
                : t("internet.modeRouterHint")}
            </p>
          </div>
          <div className="flex flex-wrap items-center gap-2">
            {isBridge && (
              <button
                type="button"
                className="btn btn-primary btn-sm"
                disabled={busy}
                onClick={() => {
                  setLanAddr(suggestLanCidr(mgmt?.address ?? undefined));
                  setSetupOpen((v) => !v);
                  setErr(null);
                }}
              >
                {setupOpen ? t("internet.cancel") : t("internet.modeSetupRouter")}
              </button>
            )}
          </div>
        </div>
      </div>

      {setupOpen && isBridge && (
        <div className="mt-4 grid gap-4 rounded-box border border-base-300 bg-base-200/40 p-4">
          <div className="grid gap-4 md:grid-cols-3">
            <div className="grid content-start gap-2">
              <span className="text-sm font-semibold">{t("internet.modeWanType")}</span>
              <div className="join">
                <button
                  type="button"
                  className={`btn btn-sm join-item ${wanKind === "dhcp" ? "btn-primary" : ""}`}
                  onClick={() => setWanKind("dhcp")}
                >
                  DHCP (IPoE)
                </button>
                <button
                  type="button"
                  className={`btn btn-sm join-item ${wanKind === "pppoe" ? "btn-primary" : ""}`}
                  onClick={() => setWanKind("pppoe")}
                >
                  PPPoE
                </button>
              </div>
              <VlanField
                value={vlan}
                onChange={setVlan}
                onBlur={() => {}}
                options={options}
                use={() => null}
                known={ready && options.length > 0}
                error={vlan !== "" && !vlanValid ? t("sfp.mgmtVlanRequired") : undefined}
              />
            </div>

            <div className="grid content-start gap-2">
              <Field
                label={t("internet.modeLanIp")}
                hint={t("internet.modeLanIpHint")}
                value={lanAddr}
                onInput={(e) => setLanAddr(e.currentTarget.value)}
                error={
                  !lanValid
                    ? t("internet.modeLanIpBad")
                    : mgmtOverlap && parsedLan && mgmtNet
                      ? t("lan.netMgmt", { net: parsedLan.text, mgmt: mgmtNet.text })
                      : undefined
                }
              />
            </div>

            <div className="grid content-start gap-2">
              <span className="text-sm font-semibold">{t("lan.dhcp")}</span>
              <div className="join">
                <button
                  type="button"
                  className={`btn btn-sm join-item ${dhcp ? "btn-primary" : ""}`}
                  onClick={() => setDhcp(true)}
                >
                  {t("internet.modeOn")}
                </button>
                <button
                  type="button"
                  className={`btn btn-sm join-item ${!dhcp ? "btn-primary" : ""}`}
                  onClick={() => setDhcp(false)}
                >
                  {t("internet.modeOff")}
                </button>
              </div>
              <p className="text-xs text-base-content/70">{t("internet.modeDhcpHint")}</p>
            </div>
          </div>

          <div className="grid gap-4 md:grid-cols-2">
            <Field
              label={t("internet.modeMac")}
              hint={t("internet.modeMacHint")}
              placeholder="00:00:5E:00:53:01"
              mono
              value={wanMac}
              onInput={(e) => setWanMac(e.currentTarget.value)}
              error={!macValid ? t("internet.modeMacBad") : undefined}
            />
          </div>

          {wanKind === "pppoe" && (
            <div className="grid gap-4 md:grid-cols-2">
              <Field
                label={t("internet.user")}
                value={pppUser}
                onInput={(e) => setPppUser(e.currentTarget.value)}
              />
              <Field
                label={t("internet.modePassword")}
                secret
                value={pppPass}
                onInput={(e) => setPppPass(e.currentTarget.value)}
              />
            </div>
          )}

          <div className="flex flex-wrap items-center gap-3">
            <button
              type="button"
              className="btn btn-primary btn-sm"
              disabled={!canSubmit}
              onClick={enableRouter}
            >
              {busy ? t("internet.saving") : t("internet.modeApplyRouter")}
            </button>
            <span className="text-xs text-base-content/70">
              {t("internet.modeTrialNote", { ip: gwIp || "192.168.100.1" })}
            </span>
          </div>
        </div>
      )}

      {(handoff?.phase === "trial" || handoff?.phase === "bridge-trial") && (
        <div role="status" className="alert alert-warning alert-soft mt-4 text-base-content">
          <TriangleAlert className="size-4 shrink-0 text-warning" aria-hidden />
          <span className="text-sm">
            {handoff.phase === "trial"
              ? t("internet.modeHandoffTrial", { ip: handoff.ip })
              : t("internet.modeBridgeTrial")}
          </span>
          <button
            type="button"
            className="btn btn-primary btn-sm"
            disabled={busy}
            onClick={confirmTrial}
          >
            <Check className="size-4" />
            {t("internet.modeConfirm")}
          </button>
        </div>
      )}

      {handoff?.phase === "done" && (
        <div role="status" className="alert alert-success alert-soft mt-4 text-base-content">
          <Check className="size-4 shrink-0 text-success" aria-hidden />
          <span className="text-sm">
            {t("internet.modeHandoffDone", {
              ip: handoff.ip,
              vlan: mgmt?.vlan ?? 4094,
            })}
          </span>
          <a
            href={`https://${handoff.ip}/`}
            className="btn btn-sm btn-primary"
            rel="noreferrer"
          >
            {`https://${handoff.ip}`}
            <ExternalLink className="size-3.5" />
          </a>
        </div>
      )}

      {err && (
        <div role="alert" className="alert alert-error alert-soft mt-4 text-sm text-base-content">
          {err}
        </div>
      )}
    </Card>
  );
}
