// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 Paweł Phan <szop.hektar_1w@icloud.com>

/*
 * Three languages: English (bundled), Spanish and Polish (lazy-loaded on
 * demand so browsers only download the active language pack). The browser's
 * language picks one at the first visit; the reader's own choice is kept in
 * localStorage after that.
 */

import {
  createContext,
  type ReactNode,
  useCallback,
  useContext,
  useEffect,
  useMemo,
  useState,
} from "react";
import { type Dictionary, en } from "./en";

export type Lang = "pl" | "en" | "es";
const KEY = "pond-lang";

const cache = new Map<Lang, Dictionary>([["en", en]]);
const loaders: Partial<Record<Lang, () => Promise<Dictionary>>> = {
  es: () => import("./es").then((m) => m.es),
  pl: () => import("./pl").then((m) => m.pl),
};

function initial(): Lang {
  try {
    const saved = localStorage.getItem(KEY);
    if (saved === "pl" || saved === "en" || saved === "es") return saved;
  } catch {
    /* no storage: follow the browser */
  }
  /* The demo speaks English to a first visitor, whatever the browser's language. */
  if (import.meta.env.MODE === "demo") return "en";
  const nav = navigator.language.toLowerCase();
  if (nav.startsWith("pl")) return "pl";
  if (nav.startsWith("es")) return "es";
  return "en";
}

/* A dotted path to a string of the dictionary, such as "nav.overview". */
type Paths<T, P extends string = ""> = {
  [K in keyof T & string]: T[K] extends string ? `${P}${K}` : Paths<T[K], `${P}${K}.`>;
}[keyof T & string];
export type Key = Paths<Dictionary>;

type Vars = Record<string, string | number>;

interface I18n {
  lang: Lang;
  setLang: (l: Lang) => void;
  t: (key: Key, vars?: Vars) => string;
}

const Context = createContext<I18n | null>(null);

export function I18nProvider({ children }: { children: ReactNode }) {
  const [lang, setLangState] = useState<Lang>(initial);
  const [dict, setDict] = useState<Dictionary>(() => cache.get(lang) ?? en);

  useEffect(() => {
    const hit = cache.get(lang);
    if (hit) {
      setDict(hit);
      return;
    }
    const load = loaders[lang];
    if (!load) {
      setDict(en);
      return;
    }
    let cancelled = false;
    load().then((loaded) => {
      cache.set(lang, loaded);
      if (!cancelled) setDict(loaded);
    });
    return () => {
      cancelled = true;
    };
  }, [lang]);

  const setLang = useCallback((l: Lang) => {
    setLangState(l);
    document.documentElement.lang = l;
    try {
      localStorage.setItem(KEY, l);
    } catch {
      /* kept for this visit only */
    }
  }, []);

  const t = useCallback(
    (key: Key, vars?: Vars) => {
      let node: unknown = dict;
      for (const part of key.split(".")) node = (node as Record<string, unknown>)[part];
      let text = typeof node === "string" ? node : key;
      if (vars)
        for (const [k, v] of Object.entries(vars)) text = text.replaceAll(`{${k}}`, String(v));
      return text;
    },
    [dict],
  );

  const value = useMemo(() => ({ lang, setLang, t }), [lang, setLang, t]);
  return <Context.Provider value={value}>{children}</Context.Provider>;
}

export function useI18n(): I18n {
  const ctx = useContext(Context);
  if (!ctx) throw new Error("useI18n outside I18nProvider");
  return ctx;
}
