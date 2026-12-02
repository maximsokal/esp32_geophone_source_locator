import { createContext, createElement, useCallback, useContext, useEffect, useRef, useState, type ReactNode } from 'react';

import { en } from './catalog.en.gen';
import type { I18nKey } from './catalog.keys.gen';

export type { I18nKey } from './catalog.keys.gen';
export type I18nLocale = 'en' | 'uk';

export type TranslatedErrorParam = string | number | Error | ((locale: I18nLocale) => string);

export class TranslatedError extends Error {
  readonly translationKey: I18nKey | null;
  readonly translationParams: Readonly<Record<string, TranslatedErrorParam>> | undefined;

  constructor(
    message: string,
    translationKey: I18nKey | null = null,
    translationParams?: Readonly<Record<string, TranslatedErrorParam>>,
  ) {
    super(message);
    this.name = 'TranslatedError';
    this.translationKey = translationKey;
    this.translationParams = translationParams;
  }

  static fromKey(
    key: I18nKey,
    params?: Readonly<Record<string, TranslatedErrorParam>>,
  ): TranslatedError {
    const messageParams: Record<string, string | number> = {};
    for (const [name, value] of Object.entries(params ?? {})) {
      messageParams[name] = value instanceof Error ? value.message : typeof value === 'function' ? value('en') : value;
    }
    return new TranslatedError(translate('en', key, messageParams), key, params);
  }
}

type PartialCatalog = Partial<Record<I18nKey, string>>;

type CatalogLoaders = {
  enLazy: () => Promise<{ enLazy: Readonly<PartialCatalog> }>;
  ukCore: () => Promise<{ uk: Readonly<PartialCatalog> }>;
  ukLazy: () => Promise<{ ukLazy: Readonly<PartialCatalog> }>;
};

const defaultLoaders: CatalogLoaders = {
  enLazy: () => import('./catalog.en.lazy.gen'),
  ukCore: () => import('./catalog.uk.gen'),
  ukLazy: () => import('./catalog.uk.lazy.gen'),
};

let activeLoaders: CatalogLoaders = defaultLoaders;

const enCoreCatalog: Readonly<PartialCatalog> = en;
let enLazyCatalog: PartialCatalog | null = null;
let enLazyPromise: Promise<void> | null = null;
let enLazyFailed = false;

let ukCoreCatalog: PartialCatalog | null = null;
let ukCorePromise: Promise<void> | null = null;
let ukCoreFailed = false;

let ukLazyCatalog: PartialCatalog | null = null;
let ukLazyPromise: Promise<void> | null = null;
let ukLazyFailed = false;

let lazyCatalogRequested = false;
let selectedLocaleSnapshot: I18nLocale = 'en';

const catalogListeners = new Set<() => void>();

function notifyCatalogListeners(): void {
  for (const listener of catalogListeners) listener();
}

export function isCoreCatalogReady(locale: I18nLocale): boolean {
  return locale === 'en' ? true : ukCoreCatalog !== null;
}

export function isLazyCatalogReady(locale: I18nLocale): boolean {
  return locale === 'en' ? enLazyCatalog !== null : enLazyCatalog !== null && ukLazyCatalog !== null;
}

function loadEnglishLazyCatalog(): Promise<void> {
  if (enLazyCatalog !== null) return Promise.resolve();
  if (enLazyPromise === null) {
    enLazyPromise = activeLoaders.enLazy().then(({ enLazy }) => {
      enLazyCatalog = { ...enLazy };
      enLazyFailed = false;
      enLazyPromise = null;
      notifyCatalogListeners();
    }).catch((error: unknown) => {
      enLazyPromise = null;
      enLazyFailed = true;
      notifyCatalogListeners();
      throw error;
    });
  }
  return enLazyPromise;
}

function loadUkrainianCoreCatalog(): Promise<void> {
  if (ukCoreCatalog !== null) return Promise.resolve();
  if (ukCorePromise === null) {
    ukCorePromise = activeLoaders.ukCore().then(({ uk }) => {
      ukCoreCatalog = uk as PartialCatalog;
      ukCoreFailed = false;
      ukCorePromise = null;
      notifyCatalogListeners();
    }).catch((error: unknown) => {
      ukCorePromise = null;
      ukCoreFailed = true;
      notifyCatalogListeners();
      throw error;
    });
  }
  return ukCorePromise;
}

function loadUkrainianLazyCatalog(): Promise<void> {
  if (ukLazyCatalog !== null) return Promise.resolve();
  if (ukLazyPromise === null) {
    ukLazyPromise = activeLoaders.ukLazy().then(({ ukLazy }) => {
      ukLazyCatalog = { ...ukLazy };
      ukLazyFailed = false;
      ukLazyPromise = null;
      notifyCatalogListeners();
    }).catch((error: unknown) => {
      ukLazyPromise = null;
      ukLazyFailed = true;
      notifyCatalogListeners();
      throw error;
    });
  }
  return ukLazyPromise;
}

function shouldLoadUkrainianLazy(): boolean {
  return selectedLocaleSnapshot === 'uk' || ukCoreCatalog !== null || ukCorePromise !== null;
}

export function loadLazyI18nCatalog(): Promise<void> {
  lazyCatalogRequested = true;
  const tasks: Promise<void>[] = [loadEnglishLazyCatalog()];
  if (shouldLoadUkrainianLazy()) {
    tasks.push(loadUkrainianLazyCatalog());
  }
  return Promise.all(tasks).then(() => undefined);
}

/**
 * Non-rejecting lazy catalog loader for React.lazy wrappers and mount effects:
 * awaits pending lazy catalog imports so components do not flash raw keys while
 * network requests are in flight, without crashing ErrorBoundary-less Suspense
 * trees or producing unhandled Promise rejections if a request fails.
 */
export function ensureLazyI18nCatalog(): Promise<void> {
  lazyCatalogRequested = true;
  const tasks: Promise<void>[] = [loadEnglishLazyCatalog().catch(() => undefined)];
  if (shouldLoadUkrainianLazy()) {
    tasks.push(loadUkrainianLazyCatalog().catch(() => undefined));
  }
  return Promise.all(tasks).then(() => undefined);
}

export function loadUkrainianCatalog(): Promise<void> {
  const tasks: Promise<void>[] = [loadUkrainianCoreCatalog()];
  if (lazyCatalogRequested) {
    tasks.push(loadUkrainianLazyCatalog());
  }
  return Promise.all(tasks).then(() => undefined);
}

export function __resetI18nForTests(customLoaders?: Partial<CatalogLoaders>): void {
  activeLoaders = customLoaders === undefined ? defaultLoaders : { ...defaultLoaders, ...customLoaders };
  enLazyCatalog = null;
  enLazyPromise = null;
  enLazyFailed = false;
  ukCoreCatalog = null;
  ukCorePromise = null;
  ukCoreFailed = false;
  ukLazyCatalog = null;
  ukLazyPromise = null;
  ukLazyFailed = false;
  lazyCatalogRequested = false;
  selectedLocaleSnapshot = 'en';
  notifyCatalogListeners();
}

const STORAGE_KEY = 'geolocator.locale';
const STORAGE_SCHEMA = 1;

export function readSavedLocale(): I18nLocale {
  try {
    const stored = window.localStorage.getItem(STORAGE_KEY);
    if (stored === null) return 'en';
    const value: unknown = JSON.parse(stored);
    if (typeof value !== 'object' || value === null || !('schema' in value) || !('locale' in value)) return 'en';
    const record = value as { schema: unknown; locale: unknown };
    return record.schema === STORAGE_SCHEMA && (record.locale === 'en' || record.locale === 'uk')
      ? record.locale
      : 'en';
  } catch {
    return 'en';
  }
}

export function persistLocale(locale: I18nLocale): void {
  try {
    window.localStorage.setItem(STORAGE_KEY, JSON.stringify({ schema: STORAGE_SCHEMA, locale }));
  } catch {
    // Storage can be denied in private or restricted browser contexts.
  }
}

interface LocaleContextValue {
  /** Locale currently used to render every translated string and formatted value. */
  locale: I18nLocale;
  /** Requested locale; remains UK while its lazy catalog is loading. */
  selectedLocale: I18nLocale;
  localeLoading: boolean;
  localeLoadFailed: boolean;
  coreCatalogReady: boolean;
  lazyCatalogReady: boolean;
  lazyCatalogLoadFailed: boolean;
  lazyVersion: number;
  setLocale: (locale: I18nLocale) => void;
}

const LocaleContext = createContext<LocaleContextValue>({
  locale: 'en',
  selectedLocale: 'en',
  localeLoading: false,
  localeLoadFailed: false,
  coreCatalogReady: true,
  lazyCatalogReady: false,
  lazyCatalogLoadFailed: false,
  lazyVersion: 0,
  setLocale: () => undefined,
});

export function LocaleProvider({ children, initialLocale }: { children?: ReactNode; initialLocale?: I18nLocale }) {
  const [selectedLocale, setSelectedLocale] = useState<I18nLocale>(() => {
    const initial = initialLocale ?? readSavedLocale();
    selectedLocaleSnapshot = initial;
    return initial;
  });
  const selectedLocaleRef = useRef(selectedLocale);
  selectedLocaleRef.current = selectedLocale;
  selectedLocaleSnapshot = selectedLocale;

  const [locale, setActiveLocale] = useState<I18nLocale>(() =>
    selectedLocale === 'uk' && ukCoreCatalog !== null ? 'uk' : 'en');
  const [localeLoading, setLocaleLoading] = useState(() => selectedLocale === 'uk' && ukCoreCatalog === null);
  const [localeLoadFailed, setLocaleLoadFailed] = useState(false);
  const [lazyVersion, setLazyVersion] = useState(0);
  const requestSeqRef = useRef(0);

  useEffect(() => {
    const listener = (): void => {
      setLazyVersion((version) => version + 1);
      if (selectedLocaleRef.current === 'uk' && ukCoreCatalog !== null) {
        setActiveLocale('uk');
        setLocaleLoading(false);
      }
    };
    catalogListeners.add(listener);
    return () => { catalogListeners.delete(listener); };
  }, []);

  useEffect(() => {
    persistLocale(selectedLocale);
  }, [selectedLocale]);

  useEffect(() => {
    const seq = ++requestSeqRef.current;
    if (selectedLocale === 'en') {
      setActiveLocale('en');
      setLocaleLoading(false);
      if (lazyCatalogRequested && enLazyCatalog === null) {
        void loadEnglishLazyCatalog().catch(() => undefined);
      }
      return;
    }

    if (lazyCatalogRequested && ukLazyCatalog === null) {
      void loadUkrainianLazyCatalog().catch(() => undefined);
    }
    if (lazyCatalogRequested && enLazyCatalog === null) {
      void loadEnglishLazyCatalog().catch(() => undefined);
    }

    if (ukCoreCatalog !== null) {
      setActiveLocale('uk');
      setLocaleLoading(false);
      return;
    }

    let active = true;
    setActiveLocale('en');
    setLocaleLoading(true);
    void loadUkrainianCoreCatalog().then(() => {
      if (active && requestSeqRef.current === seq && selectedLocaleRef.current === 'uk') {
        setActiveLocale('uk');
        setLocaleLoading(false);
      }
    }).catch(() => {
      if (active && requestSeqRef.current === seq && selectedLocaleRef.current === 'uk') {
        selectedLocaleSnapshot = 'en';
        selectedLocaleRef.current = 'en';
        setActiveLocale('en');
        setSelectedLocale('en');
        setLocaleLoading(false);
        setLocaleLoadFailed(true);
      }
    });
    return () => { active = false; };
  }, [selectedLocale]);

  const setLocale = useCallback((next: I18nLocale) => {
    selectedLocaleSnapshot = next;
    selectedLocaleRef.current = next;
    setSelectedLocale(next);
    setLocaleLoadFailed(false);
    if (next === 'en') {
      setActiveLocale('en');
      setLocaleLoading(false);
    } else if (ukCoreCatalog !== null) {
      setActiveLocale('uk');
      setLocaleLoading(false);
      if (lazyCatalogRequested && ukLazyCatalog === null) {
        void loadUkrainianLazyCatalog().catch(() => undefined);
      }
    } else {
      setActiveLocale('en');
      setLocaleLoading(true);
    }
  }, []);

  const coreCatalogReady = selectedLocale === 'en' ? true : ukCoreCatalog !== null;
  const lazyCatalogReady = selectedLocale === 'en'
    ? enLazyCatalog !== null
    : enLazyCatalog !== null && ukLazyCatalog !== null;
  const lazyInFlight = lazyCatalogRequested && (
    enLazyPromise !== null || (selectedLocale === 'uk' && ukLazyPromise !== null)
  );
  const lazyCatalogLoadFailed = enLazyFailed || (selectedLocale === 'uk' && ukLazyFailed);

  return createElement(LocaleContext.Provider, {
    value: {
      locale,
      selectedLocale,
      localeLoading: localeLoading || lazyInFlight,
      localeLoadFailed,
      coreCatalogReady,
      lazyCatalogReady,
      lazyCatalogLoadFailed,
      lazyVersion,
      setLocale,
    },
  }, children);
}

export function useLocale(): LocaleContextValue {
  return useContext(LocaleContext);
}

export function useLazyI18n(): boolean {
  const { selectedLocale, lazyCatalogReady } = useLocale();
  useEffect(() => {
    void ensureLazyI18nCatalog();
  }, [selectedLocale]);
  return lazyCatalogReady;
}

export function useT(): (key: I18nKey, params?: Readonly<Record<string, string | number>>) => string {
  const { locale, lazyVersion } = useLocale();
  return useCallback((key: I18nKey, params?: Readonly<Record<string, string | number>>) => {
    void lazyVersion;
    return translate(locale, key, params);
  }, [locale, lazyVersion]);
}

function lookupEnglish(key: I18nKey): string | undefined {
  if (Object.prototype.hasOwnProperty.call(enCoreCatalog, key)) {
    return enCoreCatalog[key];
  }
  if (enLazyCatalog !== null && Object.prototype.hasOwnProperty.call(enLazyCatalog, key)) {
    return enLazyCatalog[key];
  }
  return undefined;
}

function lookupUkrainian(key: I18nKey): string | undefined {
  if (ukCoreCatalog !== null && Object.prototype.hasOwnProperty.call(ukCoreCatalog, key)) {
    return ukCoreCatalog[key];
  }
  if (ukLazyCatalog !== null && Object.prototype.hasOwnProperty.call(ukLazyCatalog, key)) {
    return ukLazyCatalog[key];
  }
  return undefined;
}

/** Missing parameters stay visible as {name}, so incomplete translations are diagnosable. */
export function translate(
  locale: I18nLocale,
  key: I18nKey,
  params?: Readonly<Record<string, string | number>>,
): string {
  if (typeof key !== 'string') {
    return String(key);
  }

  const typedKey = key as I18nKey;
  const english = lookupEnglish(typedKey);
  const ukrainian = locale === 'uk' ? lookupUkrainian(typedKey) : undefined;
  const template = locale === 'uk' && ukrainian !== undefined && ukrainian !== ''
    ? ukrainian
    : english;
  if (template === undefined) {
    return String(key);
  }
  return template.replace(/\{([A-Za-z_][A-Za-z0-9_]*)\}/g, (placeholder, name: string) => {
    const value = params?.[name];
    return value === undefined ? placeholder : String(value);
  });
}

const EXACT_ERROR_KEYS: Readonly<Record<string, I18nKey>> = {
  CONTROL_OUTCOME_UNKNOWN: 'api.error_control_outcome_unknown',
  'Saved seismic object and session are required.': 'api.error_saved_session_required',
  'Geolocation is not supported by this browser.': 'console.error.geolocation_unsupported',
  'measurement service error': 'console.error.measurement_failed',
  'recorder error': 'console.error.recorder_failed',
  'measurement service status unavailable': 'console.error.status_unavailable',
  'Trusted HTTPS is required for WebXR.': 'xr.error.secure_context',
  'WebXR is not available in this browser.': 'xr.error.webxr_unavailable',
  'XRWebGLLayer is unavailable.': 'xr.error.layer_unavailable',
  'Unable to create WebGL for WebXR.': 'xr.error.webgl_unavailable',
  'XRFrame.getDepthInformation() is unavailable.': 'xr.error.depth_api_unavailable',
  'WebXR tracking is running, but CPU depth was not enabled.': 'xr.error.cpu_depth_unavailable',
  'Recording in progress \u2014 scan storage is paused': 'scan.storage.paused',
  'Scan save paused for a critical control action. Retry to save it.': 'scan.storage.preempted',
  'Bulk transfer paused for a critical control action. Retry when ready.': 'scan.storage.preempted',
  'ESP scan save was not accepted.': 'api.scan_save_unaccepted',
  'scan info failed': 'api.scan_info_failed',
};

/** Translate WebUI-authored errors and add a localized prefix to opaque device/browser details. */
export function formatErrorText(locale: I18nLocale, reason: unknown): string {
  if (reason instanceof TranslatedError) {
    if (reason.translationKey === null) return reason.message;
    const params: Record<string, string | number> = {};
    for (const [name, value] of Object.entries(reason.translationParams ?? {})) {
      params[name] = value instanceof Error
        ? formatErrorText(locale, value)
        : typeof value === 'function' ? value(locale) : value;
    }
    return translate(locale, reason.translationKey, params);
  }
  const message = reason instanceof Error ? reason.message : String(reason);

  const exactKey = EXACT_ERROR_KEYS[message];
  if (exactKey !== undefined) {
    return translate(locale, exactKey);
  }

  let match = /^ESP API timeout \(([\s\S]*)\)$/.exec(message);
  if (match !== null) return translate(locale, 'api.error_request_timeout', { detail: match[1] });

  match = /^ESP API network error \(([^)]*)\): ([\s\S]*)$/.exec(message);
  if (match !== null) return translate(locale, 'api.error_request_failed', { detail: `${match[1]}: ${match[2]}` });

  match = /^ESP API (\d{3}) (\S+) (\S+): ([\s\S]*)$/.exec(message);
  if (match !== null) {
    return translate(locale, 'api.error_http', {
      status: match[1], request: `${match[2]} ${match[3]}`, detail: match[4],
    });
  }

  match = /^ESP scan (save|load) timeout \((\d+) ms\)$/.exec(message);
  if (match !== null) {
    return translate(locale, match[1] === 'save' ? 'api.scan_save_timeout' : 'api.scan_load_timeout', {
      duration: match[2],
    });
  }

  match = /^ESP scan (save|load) (?:network error: |\d+: )([\s\S]*)$/.exec(message);
  if (match !== null) {
    return translate(locale, match[1] === 'save' ? 'api.scan_save_failed' : 'api.scan_load_failed', {
      detail: match[2],
    });
  }

  match = /^ESP storage cache did not become idle within (\d+) ms\.$/.exec(message);
  if (match !== null) return translate(locale, 'console.error.cache_timeout', { duration: match[1] });

  match = /^ESP (measurement_start|measurement_stop) status became unavailable before (\S+): ([\s\S]*)$/.exec(message);
  if (match !== null) {
    return translate(locale, 'console.error.transition_status_unavailable', {
      action: match[1], target: match[2], detail: formatErrorText(locale, match[3]),
    });
  }

  match = /^ESP (measurement_start|measurement_stop) did not reach (\S+) within (\d+) ms\.$/.exec(message);
  if (match !== null) {
    return translate(locale, 'console.error.transition_timeout', {
      action: match[1], target: match[2], duration: match[3],
    });
  }

  match = /^ESP (measurement_start|measurement_stop) failed: ([\s\S]*)$/.exec(message);
  if (match !== null) {
    return translate(locale, 'console.error.transition_failed', {
      action: match[1], transitionError: formatErrorText(locale, match[2]),
    });
  }

  match = /^Acquisition unavailable: ([\s\S]*)$/.exec(message);
  if (match !== null) return translate(locale, 'console.error.acquisition_unavailable', { detail: match[1] });

  match = /^Phone GPS unavailable: ([\s\S]*)$/.exec(message);
  if (match !== null) return translate(locale, 'console.error.gps_unavailable', { detail: match[1] });

  match = /^Depth access failed: ([\s\S]*)$/.exec(message);
  if (match !== null) return translate(locale, 'xr.error.depth_access_failed', { detail: match[1] });

  if (message.startsWith('WebXR negotiated GPU-optimized depth,')) {
    return translate(locale, 'xr.error.gpu_depth_only');
  }

  return translate(locale, 'web.error_prefix', { detail: message });
}
