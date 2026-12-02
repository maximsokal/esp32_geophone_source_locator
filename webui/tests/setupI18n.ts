import { beforeAll } from 'vitest';
import { loadLazyI18nCatalog } from '../src/i18n';

beforeAll(async () => {
  await loadLazyI18nCatalog();
});
