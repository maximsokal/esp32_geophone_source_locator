import { fireEvent, screen } from '@testing-library/react';
import { it, expect, vi } from 'vitest';
import { ensureLazyI18nCatalog } from '../../src/i18n';
import { ScanTransfer } from '../../src/components/ScanTransfer';
import { renderUi } from './setup';

it('retries the right transfer, never reuploads a committed scan and waits for tag writes', async()=>{
  await ensureLazyI18nCatalog();
  const retry = vi.fn(), tags = vi.fn(), next = vi.fn();
  const props = { retry, retryTags:tags, advance:next, retryAvailable:true, busy:false, saved:false };
  const view = renderUi(<ScanTransfer {...props} busy/>, 'en');
  const press = () => fireEvent.click(screen.getByRole('button'));
  press();
  expect(retry).not.toHaveBeenCalled();
  view.rerender(<ScanTransfer {...props}/>);
  press();
  expect(retry).toHaveBeenCalledOnce();
  view.rerender(<ScanTransfer {...props} saved retryAvailable={false} tagState="loading"/>);
  press();
  expect(next).not.toHaveBeenCalled();
  view.rerender(<ScanTransfer {...props} saved retryAvailable={false} tagState="error"/>);
  press();
  expect(tags).toHaveBeenCalledOnce();
  view.rerender(<ScanTransfer {...props} saved retryAvailable={false} tagState="ready"/>);
  press();
  expect(next).toHaveBeenCalledOnce();
  expect(retry).toHaveBeenCalledOnce();
});
