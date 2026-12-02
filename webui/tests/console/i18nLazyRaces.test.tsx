import { Suspense, createElement, lazy } from 'react';
import { act, create, type ReactTestRenderer } from 'react-test-renderer';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';

import {
  __resetI18nForTests,
  ensureLazyI18nCatalog,
  isCoreCatalogReady,
  isLazyCatalogReady,
  loadLazyI18nCatalog,
  loadUkrainianCatalog,
  LocaleProvider,
  translate,
  useLazyI18n,
  useLocale,
  useT,
  type I18nKey,
} from '../../src/i18n';
import { enLazy } from '../../src/i18n/catalog.en.lazy.gen';
import { uk } from '../../src/i18n/catalog.uk.gen';
import { ukLazy } from '../../src/i18n/catalog.uk.lazy.gen';

interface Deferred<T> {
  promise: Promise<T>;
  resolve: (value: T) => void;
  reject: (reason?: unknown) => void;
}

function deferred<T>(): Deferred<T> {
  let resolve!: (value: T) => void;
  let reject!: (reason?: unknown) => void;
  const promise = new Promise<T>((res, rej) => {
    resolve = res;
    reject = rej;
  });
  return { promise, resolve, reject };
}

function textOf(renderer: ReactTestRenderer): string {
  return renderer.root.findAll((node) => typeof node.type === 'string')
    .flatMap((node) => node.children.filter((child): child is string => typeof child === 'string'))
    .join(' ');
}

function flushMicrotasks(): Promise<void> {
  return new Promise((resolve) => setTimeout(resolve, 0));
}

describe('lazy i18n cold-state readiness and race conditions (#66)', () => {
  const unhandled: unknown[] = [];
  const onUnhandled = (reason: unknown): void => {
    unhandled.push(reason);
  };

  beforeEach(() => {
    vi.stubGlobal('IS_REACT_ACT_ENVIRONMENT', true);
    unhandled.length = 0;
    process.on('unhandledRejection', onUnhandled);
    __resetI18nForTests();
  });

  afterEach(() => {
    process.off('unhandledRejection', onUnhandled);
    __resetI18nForTests();
    vi.unstubAllGlobals();
  });

  it('starts genuinely cold without preloaded lazy or Ukrainian catalogs', () => {
    expect(isCoreCatalogReady('en')).toBe(true);
    expect(isLazyCatalogReady('en')).toBe(false);
    expect(isCoreCatalogReady('uk')).toBe(false);
    expect(isLazyCatalogReady('uk')).toBe(false);

    expect(translate('en', 'nav.objects')).toBe('Objects');
    expect(translate('en', 'nrf_log.panel.title')).toBe('nrf_log.panel.title');
    expect(translate('uk', 'nav.objects')).toBe('Objects');
    expect(translate('uk', 'nrf_log.panel.title')).toBe('nrf_log.panel.title');
  });

  it('keeps lazy components inside Suspense fallback until their lazy catalog arrives', async () => {
    const enGate = deferred<{ enLazy: Readonly<Partial<Record<I18nKey, string>>> }>();
    __resetI18nForTests({ enLazy: () => enGate.promise });

    const LazyPanel = lazy(() =>
      Promise.all([
        ensureLazyI18nCatalog(),
        Promise.resolve({
          default: function Panel() {
            const t = useT();
            return createElement('section', null, t('nrf_log.panel.title'));
          },
        }),
      ]).then(([, mod]) => mod));

    let renderer!: ReactTestRenderer;
    await act(async () => {
      renderer = create(
        createElement(
          LocaleProvider,
          { initialLocale: 'en' },
          createElement(Suspense, { fallback: createElement('div', null, 'Loading panel...') }, createElement(LazyPanel)),
        ),
      );
      await flushMicrotasks();
    });

    expect(textOf(renderer)).toContain('Loading panel...');
    expect(textOf(renderer)).not.toContain('nrf_log.panel.title');

    await act(async () => {
      enGate.resolve({ enLazy });
      await flushMicrotasks();
    });

    expect(textOf(renderer)).toContain(enLazy['nrf_log.panel.title']!);
    expect(textOf(renderer)).not.toContain('nrf_log.panel.title');
    renderer.unmount();
  });

  it('tracks UK core and UK lazy readiness independently when UK lazy finishes before UK core', async () => {
    const ukCoreGate = deferred<{ uk: Readonly<Partial<Record<I18nKey, string>>> }>();
    const ukLazyGate = deferred<{ ukLazy: Readonly<Partial<Record<I18nKey, string>>> }>();
    __resetI18nForTests({
      enLazy: async () => ({ enLazy }),
      ukCore: () => ukCoreGate.promise,
      ukLazy: () => ukLazyGate.promise,
    });

    function Probe() {
      const state = useLocale();
      const t = useT();
      useLazyI18n();
      return createElement(
        'div',
        {
          'data-locale': state.locale,
          'data-selected': state.selectedLocale,
          'data-core-ready': String(state.coreCatalogReady),
          'data-lazy-ready': String(state.lazyCatalogReady),
          'data-loading': String(state.localeLoading),
        },
        `${t('nav.objects')} | ${t('nrf_log.panel.title')}`,
      );
    }

    let renderer!: ReactTestRenderer;
    await act(async () => {
      renderer = create(createElement(LocaleProvider, { initialLocale: 'uk' }, createElement(Probe)));
      await flushMicrotasks();
    });

    // Resolve UK lazy FIRST while UK core is still pending!
    await act(async () => {
      ukLazyGate.resolve({ ukLazy });
      await flushMicrotasks();
    });

    const beforeCore = renderer.root.findByType('div');
    expect(beforeCore.props['data-locale']).toBe('en');
    expect(beforeCore.props['data-core-ready']).toBe('false');
    expect(beforeCore.props['data-loading']).toBe('true');
    // Core string still renders in English (never missing/leaked), lazy string also renders in English until UK core activates 'uk'.
    expect(textOf(renderer)).toBe(`Objects | ${enLazy['nrf_log.panel.title']}`);

    // loadUkrainianCatalog() must NOT short-circuit before ukCore resolves!
    let ukCatalogResolved = false;
    const ukWait = loadUkrainianCatalog().then(() => {
      ukCatalogResolved = true;
    });
    await flushMicrotasks();
    expect(ukCatalogResolved).toBe(false);

    // Now resolve UK core!
    await act(async () => {
      ukCoreGate.resolve({ uk });
      await ukWait;
      await flushMicrotasks();
    });

    const afterCore = renderer.root.findByType('div');
    expect(afterCore.props['data-locale']).toBe('uk');
    expect(afterCore.props['data-core-ready']).toBe('true');
    expect(afterCore.props['data-lazy-ready']).toBe('true');
    expect(afterCore.props['data-loading']).toBe('false');
    expect(textOf(renderer)).toBe(`${uk['nav.objects']} | ${ukLazy['nrf_log.panel.title']}`);
    expect(unhandled).toEqual([]);
    renderer.unmount();
  });

  it('handles failed lazy catalog imports without unhandled rejections and recovers on retry', async () => {
    let shouldFail = true;
    __resetI18nForTests({
      enLazy: async () => {
        if (shouldFail) throw new Error('Simulated 500 on catalog.en.lazy.gen');
        return { enLazy };
      },
      ukCore: async () => ({ uk }),
      ukLazy: async () => {
        if (shouldFail) throw new Error('Simulated 500 on catalog.uk.lazy.gen');
        return { ukLazy };
      },
    });

    function DirectLazyMount() {
      const state = useLocale();
      const t = useT();
      useLazyI18n();
      return createElement(
        'div',
        {
          'data-locale': state.locale,
          'data-lazy-failed': String(state.lazyCatalogLoadFailed),
          'data-lazy-ready': String(state.lazyCatalogReady),
        },
        `${t('nav.objects')} | ${t('nrf_log.panel.title')}`,
      );
    }

    let renderer!: ReactTestRenderer;
    await act(async () => {
      renderer = create(createElement(LocaleProvider, { initialLocale: 'uk' }, createElement(DirectLazyMount)));
      await flushMicrotasks();
    });

    const failedDiv = renderer.root.findByType('div');
    // UK core succeeded so core UI remains Ukrainian; lazy failed cleanly without unhandled rejections!
    expect(failedDiv.props['data-locale']).toBe('uk');
    expect(failedDiv.props['data-lazy-failed']).toBe('true');
    expect(failedDiv.props['data-lazy-ready']).toBe('false');
    expect(textOf(renderer)).toContain(uk['nav.objects']!);
    expect(unhandled).toEqual([]);

    // Restore network and retry!
    shouldFail = false;
    await act(async () => {
      await loadLazyI18nCatalog();
      await flushMicrotasks();
    });

    const recoveredDiv = renderer.root.findByType('div');
    expect(recoveredDiv.props['data-lazy-failed']).toBe('false');
    expect(recoveredDiv.props['data-lazy-ready']).toBe('true');
    expect(textOf(renderer)).toBe(`${uk['nav.objects']} | ${ukLazy['nrf_log.panel.title']}`);
    expect(unhandled).toEqual([]);
    renderer.unmount();
  });

  it('settles deterministically across rapid EN/UK switches while imports are pending', async () => {
    const ukCoreGate = deferred<{ uk: Readonly<Partial<Record<I18nKey, string>>> }>();
    const ukLazyGate = deferred<{ ukLazy: Readonly<Partial<Record<I18nKey, string>>> }>();
    __resetI18nForTests({
      enLazy: async () => ({ enLazy }),
      ukCore: () => ukCoreGate.promise,
      ukLazy: () => ukLazyGate.promise,
    });

    let setLocaleFn!: (next: 'en' | 'uk') => void;
    function Switcher() {
      const state = useLocale();
      setLocaleFn = state.setLocale;
      const t = useT();
      useLazyI18n();
      return createElement(
        'div',
        { 'data-locale': state.locale, 'data-selected': state.selectedLocale, 'data-loading': String(state.localeLoading) },
        `${t('nav.objects')} | ${t('nrf_log.panel.title')}`,
      );
    }

    let renderer!: ReactTestRenderer;
    await act(async () => {
      renderer = create(createElement(LocaleProvider, { initialLocale: 'en' }, createElement(Switcher)));
      await flushMicrotasks();
    });

    // Rapid switches ending on 'en' while UK promises are still pending
    await act(async () => {
      setLocaleFn('uk');
      setLocaleFn('en');
      setLocaleFn('uk');
      setLocaleFn('en');
      await flushMicrotasks();
    });

    expect(renderer.root.findByType('div').props['data-locale']).toBe('en');
    expect(renderer.root.findByType('div').props['data-selected']).toBe('en');

    // Even when the pending UK imports resolve later, active locale must remain 'en'!
    await act(async () => {
      ukCoreGate.resolve({ uk });
      ukLazyGate.resolve({ ukLazy });
      await flushMicrotasks();
    });

    expect(renderer.root.findByType('div').props['data-locale']).toBe('en');
    expect(textOf(renderer)).toBe(`Objects | ${enLazy['nrf_log.panel.title']}`);

    // Switching to 'uk' now uses the cached catalogs immediately
    await act(async () => {
      setLocaleFn('uk');
      await flushMicrotasks();
    });
    expect(renderer.root.findByType('div').props['data-locale']).toBe('uk');
    expect(textOf(renderer)).toBe(`${uk['nav.objects']} | ${ukLazy['nrf_log.panel.title']}`);
    expect(unhandled).toEqual([]);
    renderer.unmount();
  });
});
