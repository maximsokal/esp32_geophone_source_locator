import { createRoot } from 'react-dom/client';
import { LocaleProvider } from '../src/i18n';
import WorkflowScanView from '../src/features/workflow/WorkflowScanView';

createRoot(document.body.appendChild(document.createElement('div'))).render(
  <LocaleProvider initialLocale="en">
    <WorkflowScanView objectId="OBJ_0001" sessionId="S000001" finished={false} />
  </LocaleProvider>,
);
