import { lazy, Suspense, useCallback, useEffect, useMemo, useRef, useState } from 'react';
import './console.css';
import {
  capturePhoneLocation,
  createRequestOwner,
  fetchDeviceStatus,
  isRequestCancellation,
  retryPreemptedRead,
  isStorageAvailabilityError,
  retireRequestOwner,
  sendControl,
  ControlOutcomeUnknownError,
  sendWorkflowCommand,
} from './api/deviceApi';
import type { ApiRequestOwner } from './api/deviceApi';
import { DeviceStatusValidationError } from './api/deviceStatusSchema';
import type {
  DeviceStatus,
  DeviceWorkflowStatus,
  ObjectStoreState,
  PhoneLocationInput,
  RecordingSessionCollection,
} from './domain/device';
import DeviceDashboard from './features/dashboard/DeviceDashboard';
import ObjectsFeature from './features/objects/ObjectsFeature';
import { applyConfirmedObjectMutation } from './features/objects/objectMutation';
import { runAfterControlConfirmation } from './features/objects/controlConfirmation';
import {
  reconcileObjectSelection,
  type ObjectSelectionMode,
} from './features/objects/objectSelection';
import {
  measurementTransitionError,
  measurementTransitionNeedsSessionRefresh,
  retryWhileStorageBusy,
  waitForStorageCacheIdle,
  waitForMeasurementTransition,
} from './features/objects/measurementTransition';
import SensorsFeature from './features/sensors/SensorsFeature';
import PowerBanner from './components/PowerBanner';
import StorageUnavailableBanner from './components/StorageUnavailableBanner';
import { ensureLazyI18nCatalog, formatErrorText, TranslatedError, translate, useLocale, useT } from './i18n';
import type { ContinuationOutcome } from './xr/continuationOutcome';
import ScannerFeatureHost, { preloadScannerFeature } from './features/scanner/ScannerFeatureHost';
import { clientDiagnostics } from './data/clientDiagnostics';
import { ScanLaunch, confirmsScanStart } from './xr/scanLaunch';
import { canAttemptImmersiveAr } from './xr/xrLaunchPolicy';
import WorkflowPanel from './features/workflow/WorkflowPanel';
import { workflowStatusPollDelay } from './features/workflow/workflowPolling';

type XrModule = typeof import('./xr/webxrRuntime');
type ScanPreparation = { module: XrModule; supported: boolean } | { error: unknown };
type PendingScan = { origin: Screen; launch: ScanLaunch | null; cancelled: boolean };
type Screen = 'dashboard' | 'objects' | 'sensors' | 'workflow' | 'scanner';
const MAX_CONSOLE_ERROR_LENGTH = 200;

const LOCAL_OBJECT_MUTATION_ACTIONS = new Set([
  'create_object',
  'activate_object',
  'delete_object',
  'rename_object',
  'set_object_cable_length',
  'set_default_cable_length',
  'set_object_location',
  'measurement_start',
]);

const MEASUREMENT_TRANSITION_ACTIONS = new Set(['measurement_start', 'measurement_stop']);

function transportFailure(message: string): boolean {
  return message.includes('network error') || message.includes('timeout');
}

function boundErrorText(message: string): string {
  return message.length <= MAX_CONSOLE_ERROR_LENGTH
    ? message
    : `${message.slice(0, MAX_CONSOLE_ERROR_LENGTH - 1)}…`;
}

const LiveSeismicPanel = lazy(() =>
  Promise.all([ensureLazyI18nCatalog(), import('./features/seismic/LiveSeismicPanel')]).then(([, module]) => module));

function pollingAllowed(): boolean {
  if (typeof document !== 'undefined' &&
      (document.visibilityState === 'hidden' || document.hidden === true)) {
    return false;
  }
  return typeof navigator === 'undefined' || navigator.onLine !== false;
}

interface StatusPollController {
  onControlSettled: (authoritativeStatusRead: boolean) => void;
  cadenceChanged: () => void;
}

export default function DeviceConsoleApp() {
  const { locale, selectedLocale, localeLoading, localeLoadFailed, setLocale } = useLocale();
  const t = useT();
  const [screen, setScreen] = useState<Screen>('dashboard');
  const [status, setStatus] = useState<DeviceStatus | null>(null);
  const [objects, setObjects] = useState<ObjectStoreState | null>(null);
  const [sessions, setSessions] = useState<RecordingSessionCollection | null>(null);
  const [selectedId, setSelectedId] = useState<string | null>(null);
  /* Session scans use both IDs; the workflow intentionally passes a null
   * session so the scanner saves into the object's pre-record staging area. */
  const [scannerSessionId, setScannerSessionId] = useState<string | null>(null);
  const [scanPreparation, setScanPreparation] = useState<ScanPreparation | null>(null);
  const scanPreparationRef = useRef<ScanPreparation | null>(null);
  const pendingScan = useRef<PendingScan | null>(null);
  const [scanStarting, setScanStarting] = useState(false);
  const [scanLaunchError, setScanLaunchError] = useState<unknown>(null);
  const [preparedScan, setPreparedScan] = useState<ScanLaunch>();
  const scannerLaunch = useRef<ScanLaunch | undefined>(undefined);
  const disposedLaunch = (launch: ScanLaunch): Promise<void> => launch.close().catch((reason: unknown) => {
    clientDiagnostics.warn('XR_ONE_TAP_END_FAILED', reason);
  });

  useEffect(() => () => {
    const pending = pendingScan.current;
    if (pending !== null) {
      pending.cancelled = true;
      if (pending.launch !== null) void disposedLaunch(pending.launch);
    }
    if (scannerLaunch.current !== undefined) void disposedLaunch(scannerLaunch.current);
  }, []);

  useEffect(() => {
    if ((screen !== 'workflow' && screen !== 'objects') || scanPreparationRef.current !== null) return;
    let current = true;
    void Promise.all([import('./xr/webxrRuntime'), preloadScannerFeature()]).then(async ([module]) => {
      const capabilities = await module.probeWebXrCapabilities();
      if (!current) return;
      const prepared = { module, supported: canAttemptImmersiveAr(capabilities) };
      scanPreparationRef.current = prepared;
      setScanPreparation(prepared);
    }).catch((error: unknown) => {
      if (!current) return;
      scanPreparationRef.current = { error };
      setScanPreparation({ error });
    });
    return () => { current = false; };
  }, [screen]);

  useEffect(() => {
    const pending = pendingScan.current;
    if (pending !== null && pending.origin !== screen) {
      pending.cancelled = true;
      if (pending.launch !== null) void disposedLaunch(pending.launch);
    }
    if (screen !== 'scanner' && scannerLaunch.current !== undefined) {
      void disposedLaunch(scannerLaunch.current);
      scannerLaunch.current = undefined;
      setPreparedScan(undefined);
    }
  }, [screen]);

  /* The recording the workflow just made: Objects opens with it selected, once. */
  const [preselectSessionId, setPreselectSessionId] = useState<string | null>(null);
  const [linkError, setLinkError] = useState<unknown | null>(null);
  const [workspaceError, setWorkspaceError] = useState<unknown | null>(null);
  /* How the last Continue scan ended when it did not merge (TASK 05): shown on the workflow page too, because the operator may have left the scanner meanwhile. */
  const [continuationNotice, setContinuationNotice] = useState<ContinuationOutcome | null>(null);
  const [busy, setBusy] = useState(false);
  const [webPreview, setWebPreview] = useState(false);
  const signalsDialog = useRef<HTMLDialogElement>(null);
  const [signalsOpen, setSignalsOpen] = useState(false);
  const storageUnavailable = status?.storage_available === false;
  const storageUnavailableRef = useRef(storageUnavailable);
  storageUnavailableRef.current = storageUnavailable;
  const previousStorageUnavailableRef = useRef(storageUnavailable);
  const objectRefreshEpoch = useRef(0);
  const sessionRefreshEpoch = useRef(0);
  const objectsRef = useRef<ObjectStoreState | null>(null);
  const reconcileTimer = useRef<number | null>(null);
  const controlsInFlightRef = useRef(0);
  const requestOwnerRef = useRef<ApiRequestOwner | null>(null);
  const pollControllerRef = useRef<StatusPollController | null>(null);
  const storageRecoveryOwedRef = useRef(false);
  const refreshWorkspaceAfterStorageRecoveryRef = useRef<() => void>(() => undefined);
  const workflowStepRef = useRef(status?.workflow?.step);
  const observedWorkflowStepRef = useRef(status?.workflow?.step);
  const workflowResumeAppliedRef = useRef(false);
  workflowStepRef.current = status?.workflow?.step;

  useEffect(() => {
    const owner = createRequestOwner();
    requestOwnerRef.current = owner;
    return () => {
      if (requestOwnerRef.current === owner) requestOwnerRef.current = null;
      retireRequestOwner(owner);
    };
  }, []);

  useEffect(() => {
    const workflow = status?.workflow;
    const previousStep = observedWorkflowStepRef.current;
    observedWorkflowStepRef.current = workflow?.step;
    if (workflow === undefined) return;
    if (previousStep !== undefined && workflow.step !== previousStep) clientDiagnostics.info('WORKFLOW_STEP', { from: previousStep, to: workflow.step });
    if (workflow.step === 'SCANNING' && pendingScan.current !== null) return;
    if (workflow.step === 'SCANNING' && previousStep !== 'SCANNING') {
      workflowResumeAppliedRef.current = true;
      if (workflow.object_id) setSelectedId(workflow.object_id);
      setScannerSessionId(null);
      setScreen('scanner');
      return;
    }
    if (workflowResumeAppliedRef.current) return;
    workflowResumeAppliedRef.current = true;
    if (workflow.step === 'IDLE' || workflow.step === 'OBJECT') return;
    if (workflow.object_id) setSelectedId(workflow.object_id);
    if (workflow.step === 'SCANNING') {
      setScannerSessionId(null);
      setScreen('scanner');
    } else {
      setScreen('workflow');
    }
  }, [status?.workflow]);

  const refreshStatus = useCallback(async (): Promise<boolean> => {
    const owner = requestOwnerRef.current;
    if (owner === null) return false;
    try {
      const next = await retryPreemptedRead(() => fetchDeviceStatus(false, undefined, { owner, preemptible: true }));
      if (requestOwnerRef.current !== owner) return false;
      setStatus(next);
      setLinkError(null);
      setWorkspaceError((current: unknown) => current instanceof DeviceStatusValidationError ? null : current);
      return true;
    }
    catch (reason) {
      if (requestOwnerRef.current !== owner) return false;
      // Critical commands intentionally interrupt status reads. The link is still usable.
      if (isRequestCancellation(reason)) return false;
      setLinkError(reason);
      return false;
    }
  }, []);

  const refreshObjects = useCallback(async (
    preferredSelectedId: string | null = null,
    selectionMode: ObjectSelectionMode = 'preserve',
  ): Promise<ObjectStoreState | null> => {
    const epoch = ++objectRefreshEpoch.current;
    const owner = requestOwnerRef.current;
    if (owner === null) return null;
    if (storageUnavailableRef.current) {
      objectsRef.current = null;
      setObjects(null);
      setSessions(null);
      setWorkspaceError(null);
      return null;
    }
    try {
      const next = await retryWhileStorageBusy(
        () => fetchDeviceStatus(true, undefined, { owner, preemptible: true }),
        () => requestOwnerRef.current === owner && epoch === objectRefreshEpoch.current);
      if (requestOwnerRef.current !== owner || epoch !== objectRefreshEpoch.current) return null;

      if (next.storage_available === false) {
        setStatus(next);
        objectsRef.current = null;
        setObjects(null);
        setSessions(null);
        setLinkError(null);
        setWorkspaceError(null);
        return null;
      }

      const nextStore = next.object_store ?? null;
      setStatus(next);
      objectsRef.current = nextStore;
      setObjects(nextStore);
      setSelectedId((current) => reconcileObjectSelection(
        nextStore,
        current,
        preferredSelectedId,
        selectionMode,
      ));
      setLinkError(null);
      setWorkspaceError(nextStore?.available === false
        ? TranslatedError.fromKey('console.error.object_store_unavailable', {
          detail: nextStore.error ?? TranslatedError.fromKey('objects.storage_error'),
        })
        : null);
      return nextStore?.available === false ? null : nextStore;
    }
    catch (reason) {
      if (requestOwnerRef.current !== owner || epoch !== objectRefreshEpoch.current) return null;
      setWorkspaceError(reason);
      if (reason instanceof DeviceStatusValidationError) setLinkError(reason);
      return null;
    }
  }, []);

  const refreshSessions = useCallback(async (objectId: string | null): Promise<boolean> => {
    const owner = requestOwnerRef.current;
    if (owner === null) return false;
    const epoch = ++sessionRefreshEpoch.current;
    if (objectId === null) {
      setSessions(null);
      return true;
    }
    if (storageUnavailableRef.current) {
      setSessions(null);
      return false;
    }

    try {
      /* Sessions are an SD model of one object; do not re-read every object profile. */
      const next = await retryWhileStorageBusy(
        () => fetchDeviceStatus(false, objectId, { owner, preemptible: true }),
        () => requestOwnerRef.current === owner && epoch === sessionRefreshEpoch.current);
      if (requestOwnerRef.current !== owner || epoch !== sessionRefreshEpoch.current) return true;
      setStatus(next);
      if (next.storage_available === false) {
        objectsRef.current = null;
        setObjects(null);
        setSessions(null);
        setLinkError(null);
        setWorkspaceError(null);
        return false;
      }
      setSessions(next.recording_sessions ?? null);
      setLinkError(null);
      setWorkspaceError((current: unknown) => current instanceof DeviceStatusValidationError ? null : current);
      return next.recording_sessions?.available !== false;
    }
    catch (reason) {
      if (requestOwnerRef.current !== owner || epoch !== sessionRefreshEpoch.current) return false;
      setWorkspaceError(reason);
      if (reason instanceof DeviceStatusValidationError) setLinkError(reason);
      return false;
    }
  }, []);

  refreshWorkspaceAfterStorageRecoveryRef.current = () => {
    void refreshObjects();
    if (screen === 'objects') void refreshSessions(selectedId);
  };

  const scheduleObjectReconcile = useCallback((selectionMode: ObjectSelectionMode): void => {
    if (reconcileTimer.current !== null) {
      window.clearTimeout(reconcileTimer.current);
    }
    reconcileTimer.current = window.setTimeout(() => {
      reconcileTimer.current = null;
      void refreshObjects(null, selectionMode);
    }, 1200);
  }, [refreshObjects]);

  /*
   * Poll ownership contract: hidden/offline pauses clear the timer; resume does
   * one immediate read and then restores cadence. A tick during a control is
   * owed once; the final control's successful transition read satisfies it,
   * otherwise one immediate read runs after that control settles.
   */
  useEffect(() => {
    let cancelled = false;
    let timer: number | null = null;
    let failures = 0;
    let readInFlight = false;
    let refreshOwed = false;
    let wasAllowed = pollingAllowed();

    const clearTimer = (): void => {
      if (timer !== null) {
        window.clearTimeout(timer);
        timer = null;
      }
    };

    let poll: () => Promise<void>;
    const schedule = (delay: number): void => {
      if (cancelled || !pollingAllowed()) return;
      clearTimer();
      timer = window.setTimeout(() => {
        timer = null;
        void poll();
      }, delay);
    };

    poll = async (): Promise<void> => {
      if (cancelled || !pollingAllowed()) {
        clearTimer();
        return;
      }
      if (controlsInFlightRef.current > 0) {
        refreshOwed = true;
        schedule(workflowStatusPollDelay(workflowStepRef.current, true, 0));
        return;
      }
      if (readInFlight) return;

      refreshOwed = false;
      readInFlight = true;
      const ok = await refreshStatus();
      readInFlight = false;
      if (cancelled) return;
      failures = ok ? 0 : Math.min(failures + 1, 4);
      if (!pollingAllowed()) return;
      if (controlsInFlightRef.current === 0 && refreshOwed) {
        refreshOwed = false;
        clearTimer();
        void poll();
        return;
      }
      schedule(workflowStatusPollDelay(workflowStepRef.current, ok, failures));
    };

    // The link may be back: forget the error backoff and read at once (a read already in flight schedules the next).
    const resume = (): void => {
      wasAllowed = true;
      failures = 0;
      clearTimer();
      void poll();
    };
    const onEnvironmentChange = (): void => {
      if (!pollingAllowed()) {
        wasAllowed = false;
        clearTimer();
        return;
      }
      if (!wasAllowed) resume();
    };
    const onOnline = (): void => {
      if (pollingAllowed()) resume();
    };

    const visibilityDocument = typeof document === 'undefined' ? undefined : document;
    const browserWindow = typeof window === 'undefined' ? undefined : window;
    if (typeof visibilityDocument?.addEventListener === 'function') {
      visibilityDocument.addEventListener('visibilitychange', onEnvironmentChange);
    }
    if (typeof browserWindow?.addEventListener === 'function') {
      browserWindow.addEventListener('online', onOnline);
      browserWindow.addEventListener('offline', onEnvironmentChange);
    }

    pollControllerRef.current = {
      onControlSettled: (authoritativeStatusRead) => {
        if (controlsInFlightRef.current > 0) return;
        if (authoritativeStatusRead) {
          refreshOwed = false;
          clearTimer();
          if (!readInFlight && pollingAllowed()) {
            schedule(workflowStatusPollDelay(workflowStepRef.current, true, 0));
          }
          return;
        }
        if (!refreshOwed || !pollingAllowed()) return;
        if (readInFlight) {
          clearTimer();
          return;
        }
        refreshOwed = false;
        clearTimer();
        void poll();
      },
      cadenceChanged: () => {
        failures = 0;
        clearTimer();
        if (!readInFlight && pollingAllowed()) {
          schedule(workflowStatusPollDelay(workflowStepRef.current, true, 0));
        }
      },
    };

    if (wasAllowed) schedule(workflowStatusPollDelay(workflowStepRef.current, true, 0));
    return () => {
      cancelled = true;
      clearTimer();
      if (pollControllerRef.current !== null) pollControllerRef.current = null;
      if (typeof visibilityDocument?.removeEventListener === 'function') {
        visibilityDocument.removeEventListener('visibilitychange', onEnvironmentChange);
      }
      if (typeof browserWindow?.removeEventListener === 'function') {
        browserWindow.removeEventListener('online', onOnline);
        browserWindow.removeEventListener('offline', onEnvironmentChange);
      }
    };
  }, [refreshStatus]);

  const pollCadence = workflowStatusPollDelay(status?.workflow?.step, true, 0);
  const previousPollCadence = useRef(pollCadence);
  useEffect(() => {
    if (previousPollCadence.current === pollCadence) return;
    previousPollCadence.current = pollCadence;
    pollControllerRef.current?.cadenceChanged();
  }, [pollCadence]);

  /* Populate Home/Objects from one extended request. */
  useEffect(() => {
    void refreshObjects();
  }, [refreshObjects]);

  useEffect(() => {
    const wasUnavailable = previousStorageUnavailableRef.current;
    previousStorageUnavailableRef.current = storageUnavailable;
    if (wasUnavailable === storageUnavailable) return;
    if (storageUnavailable) {
      objectRefreshEpoch.current += 1;
      sessionRefreshEpoch.current += 1;
      objectsRef.current = null;
      setObjects(null);
      setSessions(null);
      setWorkspaceError(null);
      return;
    }
    /* Refill the object cache once after recovery instead of replaying every screen effect. */
    if (controlsInFlightRef.current > 0) {
      storageRecoveryOwedRef.current = true;
      return;
    }
    refreshWorkspaceAfterStorageRecoveryRef.current();
  }, [refreshSessions, refreshObjects, screen, selectedId, storageUnavailable]);

  /*
   * Reconcile the complete object database infrequently. Confirmed web writes
   * are projected into React state immediately; this slow read is only for
   * physical-UI/other-client changes and recovery from an ambiguous transport
   * failure. Crucially, changing selectedId no longer triggers a full SD scan.
   */
  useEffect(() => {
    if (screen !== 'objects') return undefined;

    void refreshObjects();
    const slow = window.setInterval(() => {
      if (pollingAllowed() && controlsInFlightRef.current === 0) void refreshObjects();
    }, 60000);
    return () => window.clearInterval(slow);
  }, [refreshObjects, screen]);

  /* Selecting an object needs only its session list, not all object profiles. */
  useEffect(() => {
    if (screen !== 'objects') return undefined;
    void refreshSessions(selectedId);
    return undefined;
  }, [refreshSessions, screen, selectedId]);

  useEffect(() => () => {
    if (reconcileTimer.current !== null) window.clearTimeout(reconcileTimer.current);
  }, []);

  const runControl = useCallback(async (
    action: string,
    payload: Record<string, unknown> = {},
  ): Promise<boolean> => {
    const owner = requestOwnerRef.current;
    if (owner === null) return false;
    const isCurrentRequestOwner = (): boolean => requestOwnerRef.current === owner;
    const followsActive = action === 'create_object' || action === 'activate_object';
    const selectionMode: ObjectSelectionMode = followsActive ? 'active' : 'preserve';
    let authoritativeStatusRead = false;
    const readTransitionStatus = async (): Promise<DeviceStatus> => {
      const next = await fetchDeviceStatus(false, undefined, { owner, preemptible: true });
      if (isCurrentRequestOwner()) authoritativeStatusRead = true;
      return next;
    };

    controlsInFlightRef.current += 1;
    setBusy(true);
    try {
      return await runAfterControlConfirmation(sendControl(action, payload), async (result) => {
      if (!isCurrentRequestOwner()) return false;
      const currentStore = objectsRef.current;
      const projectedStore = applyConfirmedObjectMutation(currentStore, action, payload, result);
      if (projectedStore !== currentStore) {
        objectsRef.current = projectedStore;
        setObjects(projectedStore);
      }

      const preferredSelectedId = action === 'create_object'
        ? result.object_id ?? null
        : (action === 'activate_object' || action === 'measurement_start')
          && typeof payload.object_id === 'string'
          ? payload.object_id
          : null;

      if (preferredSelectedId !== null) {
        setSelectedId(preferredSelectedId);
      }
      else if (action === 'delete_object' && projectedStore !== null) {
        setSelectedId((current) => reconcileObjectSelection(projectedStore, current));
      }

      setWorkspaceError(null);
      setLinkError(null);

      if (MEASUREMENT_TRANSITION_ACTIONS.has(action)) {
        /*
         * measurement_start/stop only enqueue work. Do not read the SD-backed
         * session model on the HTTP 200 boundary: STARTING/STOPPING may still
         * be draining, syncing, closing, and writing metadata. The status
         * endpoint exposes the measurement service's terminal transition.
         */
        const transitionStatus = await waitForMeasurementTransition(
          action as 'measurement_start' | 'measurement_stop',
          readTransitionStatus,
        );
        if (!isCurrentRequestOwner()) return false;
        setStatus(transitionStatus);
        if (measurementTransitionNeedsSessionRefresh(
          action as 'measurement_start' | 'measurement_stop',
        )) {
          /* REVIEW means recorder finalization is complete, but the
           * asynchronous SD-backed status-cache refresh may still be between
           * invalidate and publish. Wait on fast RAM status before asking for
           * the cached session list, otherwise the expected 503 becomes a UI
           * error immediately after every STOP. */
          const cacheIdleStatus = await waitForStorageCacheIdle(
            readTransitionStatus,
          );
          if (!isCurrentRequestOwner()) return false;
          setStatus(cacheIdleStatus);
          const confirmedObjectId = selectedId
            ?? transitionStatus.measurement?.object_id
            ?? transitionStatus.recording?.object_id
            ?? null;
          await refreshSessions(confirmedObjectId);
        }
        const transitionError = measurementTransitionError(transitionStatus);
        if (transitionError !== null) {
          throw TranslatedError.fromKey('console.error.transition_failed', {
            action,
            transitionError,
          });
        }
      }
      else if (!LOCAL_OBJECT_MUTATION_ACTIONS.has(action)) {
        authoritativeStatusRead = await refreshStatus();
      }

      return true;
      });
    }
    catch (reason) {
      if (!isCurrentRequestOwner()) return false;
      const rawMessage = reason instanceof Error ? reason.message : String(reason);

      /*
       * Never replay a write whose reply was lost: it might already be durable
       * on SD. A delayed authoritative GET is safe and, unlike the old code,
       * does not block the button handler or race the fast status poll.
       */
      const storageAvailabilityFailure = isStorageAvailabilityError(reason);
      const unknownOutcome = reason instanceof ControlOutcomeUnknownError;
      if (!storageAvailabilityFailure && (unknownOutcome || transportFailure(rawMessage)) && LOCAL_OBJECT_MUTATION_ACTIONS.has(action)) {
        scheduleObjectReconcile(selectionMode);
      }
      else if (!storageAvailabilityFailure && action === 'measurement_start') {
        /* Reconcile the authoritative selection after a rejected or failed
         * async START; admission itself is reject-safe before activation. */
        scheduleObjectReconcile('active');
      }

      setWorkspaceError(reason);
      if (unknownOutcome || transportFailure(rawMessage)) setLinkError(reason);
      return false;
    }
    finally {
      controlsInFlightRef.current = Math.max(0, controlsInFlightRef.current - 1);
      if (controlsInFlightRef.current === 0 && isCurrentRequestOwner()) {
        if (storageRecoveryOwedRef.current) {
          storageRecoveryOwedRef.current = false;
          refreshWorkspaceAfterStorageRecoveryRef.current();
        }
        pollControllerRef.current?.onControlSettled(authoritativeStatusRead);
      }
      if (isCurrentRequestOwner()) setBusy(false);
    }
  }, [refreshSessions, refreshStatus, scheduleObjectReconcile, selectedId]);

  const remote = status?.acquisition?.preview?.source === 'PB2';
  const previewRequest = useRef(0);
  const setPreview = async (running: boolean) => {
    const request = ++previewRequest.current;
    if (!running) setWebPreview(false);
    if (remote) return;
    const ok = await runControl(running ? 'acquisition_start' : 'acquisition_stop');
    if (ok && running && request === previewRequest.current) setWebPreview(true);
  };

  useEffect(() => {
    if (remote) {
      ++previewRequest.current;
      setWebPreview(false);
      return;
    }
    if (!webPreview) return undefined;
    const renewal = window.setInterval(() => {
      if (pollingAllowed() && controlsInFlightRef.current === 0) {
        void runControl('acquisition_start');
      }
    }, 10000);
    return () => window.clearInterval(renewal);
  }, [webPreview, runControl, remote]);

  const selectedObject = useMemo(
    () => objects?.objects.find((object) => object.id === selectedId)
      ?? objects?.objects.find((object) => object.active)
      ?? null,
    [objects, selectedId],
  );

  const openActive = () => {
    const id = objects?.active_id ?? objects?.objects.find((object) => object.active)?.id;
    if (id !== undefined) setSelectedId(id);
    setScreen('objects');
  };


  const openScanner = (objectId: string, sessionId: string | null): void => {
    setSelectedId(objectId);
    setScannerSessionId(sessionId);
    setScreen('scanner');
  };

  const startFreshScan = (objectId: string, sessionId: string | null, generation?: number): void => {
    if (pendingScan.current !== null || scannerLaunch.current !== undefined) {
      clientDiagnostics.info('XR_ONE_TAP_SKIPPED', { reason: 'launch_already_owned', objectId, sessionId });
      return;
    }
    const prepared = scanPreparationRef.current;
    const reject = (cause: string, error: unknown, logged: unknown = error): void => {
      clientDiagnostics.warn('XR_ONE_TAP_FAILED', { cause, objectId, sessionId, generation, error: String(logged) });
      setScanLaunchError(error);
      void clientDiagnostics.flush();
    };
    if (prepared === null) {
      reject('preparation', TranslatedError.fromKey('console.loading_xr'));
      return;
    }
    if ('error' in prepared) {
      reject('preparation', TranslatedError.fromKey('console.scanner.chunk_load_failed'), prepared.error);
      return;
    }
    if (!prepared.supported) {
      reject('unsupported', TranslatedError.fromKey('xr.launch.unsupported'));
      return;
    }
    if (navigator.userActivation?.isActive === false) {
      reject('activation', TranslatedError.fromKey('xr.launch.activation'));
      return;
    }

    const pending: PendingScan = { origin: screen, launch: null, cancelled: false };
    pendingScan.current = pending;
    let request: ReturnType<XrModule['requestImmersiveAr']> | undefined;
    let launch: ScanLaunch;
    try {
      clientDiagnostics.info('XR_ONE_TAP_LAUNCH', { objectId, sessionId, generation });
      clientDiagnostics.info('XR_START_REQUEST', { objectId, sessionId, generation });
      request = prepared.module.requestImmersiveAr();
      launch = new ScanLaunch(new prepared.module.WebXrRuntime());
    } catch (error) {
      void request?.then((session) => session.end()).catch((reason: unknown) => {
        clientDiagnostics.warn('XR_ONE_TAP_END_FAILED', reason);
      });
      pendingScan.current = null;
      reject('browser_request', error);
      return;
    }
    pending.launch = launch;
    setScanStarting(true);
    setScanLaunchError(null);
    void clientDiagnostics.flush();

    void (async () => {
      let handedOff = false;
      let failureStage = 'browser_request';
      try {
        if (!await launch.reserve(request) || pending.cancelled) return;
        clientDiagnostics.info('XR_ONE_TAP_GRANTED', { objectId, sessionId, generation });

        let confirmed: DeviceWorkflowStatus | undefined;
        if (generation !== undefined) {
          failureStage = 'workflow';
          const result = await sendWorkflowCommand('SCAN_START', generation);
          if (result.ok) {
            confirmed = result.workflow;
          } else if (result.reason === 'unknown_outcome') {
            clientDiagnostics.warn('XR_SCAN_START_RECONCILE', { objectId, generation });
            const latest = await fetchDeviceStatus(false, undefined, { preemptible: false });
            confirmed = latest.workflow;
            if (!confirmsScanStart(confirmed, objectId, generation)) {
              observedWorkflowStepRef.current = latest.workflow?.step;
              setStatus(latest);
              throw new ControlOutcomeUnknownError();
            }
          } else {
            if (result.reason === 'stale' || result.reason === 'not_allowed') await refreshStatus();
            throw result.reason === 'error' ? new Error(result.message) : TranslatedError.fromKey('workflow.state_changed');
          }

          if (!confirmsScanStart(confirmed, objectId, generation)) {
            await refreshStatus();
            throw TranslatedError.fromKey('workflow.state_changed');
          }

          if (!launch.active || pending.cancelled) {
            clientDiagnostics.info('XR_SCAN_START_CANCELLED', { objectId, generation: confirmed!.generation });
            // BACK uses the acknowledged generation as a compare-and-set. Never undo a later workflow.
            const rollback = await sendWorkflowCommand('BACK', confirmed!.generation);
            if (rollback.ok) setStatus((current) => current === null ? current : { ...current, workflow: rollback.workflow });
            else {
              await refreshStatus();
              throw TranslatedError.fromKey('workflow.state_changed');
            }
            return;
          }
          setStatus((current) => current === null ? current : { ...current, workflow: confirmed });
          clientDiagnostics.info('XR_SCAN_START_CONFIRMED', { objectId, generation: confirmed!.generation });
          if (!confirmed!.layout && confirmed!.has_scan === true) {
            await disposedLaunch(launch);
            openScanner(objectId, sessionId);
            return;
          }
        }

        if (!launch.active || pending.cancelled) return;
        scannerLaunch.current = launch;
        setPreparedScan(launch);
        handedOff = true;
        openScanner(objectId, sessionId);
      } catch (error) {
        if (!pending.cancelled) reject(failureStage, error);
      } finally {
        if (!handedOff) await disposedLaunch(launch);
        pendingScan.current = null;
        setScanStarting(false);
      }
    })();
  };

  const returnToWorkflowFromScanner = async (advance = true, saved = false): Promise<void> => {
    if (scannerSessionId !== null) {
      setScreen('objects');
      return;
    }
    if (advance) setScreen('workflow');
    const owner = requestOwnerRef.current;
    if (owner === null) return;
    try {
      const latest = await fetchDeviceStatus(false, undefined, { owner, preemptible: false });
      if (requestOwnerRef.current !== owner) return;
      setStatus(latest);
      if (latest.workflow?.step === 'SCANNING' && Number.isSafeInteger(latest.workflow.generation)) {
        /* A scan already saved is accepted, not thrown away: BACK would land on "start a 3D scan?" again (phone run 2026-11-22). Only an empty scanner goes back. */
        const command = saved || latest.workflow.has_scan === true ? 'SCAN_COMPLETE' : 'BACK';
        const result = await sendWorkflowCommand(command, latest.workflow.generation);
        if (requestOwnerRef.current !== owner) return;
        if (result.ok) setStatus({ ...latest, workflow: result.workflow });
        else {
          if (result.reason === 'unknown_outcome') setWorkspaceError(new ControlOutcomeUnknownError());
          await refreshStatus();
        }
      }
    } catch (reason) {
      setWorkspaceError(reason);
      await refreshStatus();
    }
  };

  /* The device is told the scan is complete as soon as it is saved, but the operator stays on the result: the scan (and the sensors on
     it) is what they want to look at. The button returns to the workflow for placement review. */
  const completeWorkflowScan = (advance = false) => returnToWorkflowFromScanner(advance, true);

  if (screen === 'scanner') {
    const step = status?.workflow?.step;
    const scannerObjectId = selectedId ?? objects?.active_id ?? null;
    return (
      <div className="scanner-feature-shell">
        <button className="console-floating-back" onClick={() => { void returnToWorkflowFromScanner(); }}>{scannerSessionId === null && (step === 'SCAN_REVIEW' || step === 'RECORD_READY') ? t('workflow.action.back') : t('console.back_object')}</button>
        <StorageUnavailableBanner status={status} />
        <ScannerFeatureHost
          objectId={scannerObjectId}
          sessionId={scannerSessionId}
          status={status}
          preparedScan={preparedScan}
          onPreparedScanDiscard={() => {
            const launch = scannerLaunch.current;
            if (launch !== undefined) void disposedLaunch(launch);
            scannerLaunch.current = undefined;
            setPreparedScan(undefined);
          }}
          onBack={() => { void returnToWorkflowFromScanner(); }}
          onDashboard={() => setScreen('dashboard')}
          onScanSaved={completeWorkflowScan}
          onContinuationOutcome={(outcome) => setContinuationNotice(outcome.state === 'success' ? null : outcome)}
        />
      </div>
    );
  }

  const apiOnline = status !== null && linkError === null;
  const apiLabel = status === null && linkError === null ? t('console.api_connecting') : apiOnline ? t('console.api_link') : t('console.api_error');
  const scanLaunchMessage = scanLaunchError === null ? null : boundErrorText(formatErrorText(locale, scanLaunchError));
  // A failed import() is remembered by the browser for the page's life: only a reload brings the scanner back.
  const reloadForScanner = scanLaunchError !== null && scanPreparation !== null && 'error' in scanPreparation
    ? () => window.location.reload() : undefined;
  const pageErrorReason = workspaceError ?? linkError;
  const pageError = pageErrorReason === null ? null : boundErrorText(formatErrorText(locale, pageErrorReason));

  return (
    <main className="device-console-shell">
      <header className="console-topbar">
        <button className="brand-button" onClick={() => setScreen('dashboard')}>
          <span>GEOLOCATOR</span>
          <small>{selectedObject?.name ?? 'ESP32-S3'}</small>
        </button>
        <nav>
          <button aria-pressed={screen === 'dashboard'} onClick={() => setScreen('dashboard')}>{t('nav.home')}</button>
          <button aria-pressed={screen === 'objects'} onClick={() => setScreen('objects')}>{t('nav.objects')}</button>
          <button aria-pressed={screen === 'sensors'} onClick={() => setScreen('sensors')}>{t('nav.sensors')}</button>
          <button aria-pressed={screen === 'workflow'} onClick={() => setScreen('workflow')}>{t('workflow.nav')}</button>
          <button aria-haspopup="dialog" onClick={() => {
            signalsDialog.current?.showModal();
            setSignalsOpen(true);
          }}>{t('nav.live')}</button>
        </nav>
        <div className="console-topbar-actions">
          <label className="locale-picker">
            <span className="sr-only">{t('web.locale_label')}</span>
            {/* The selector shows the requested locale; content stays EN until UK is ready. */}
            <select aria-label={t('web.locale_label')} aria-busy={localeLoading} value={selectedLocale} onChange={(event) => setLocale(event.target.value as 'en' | 'uk')}>
              <option value="en">EN</option>
              <option value="uk">UK</option>
            </select>
          </label>
          {(localeLoading || localeLoadFailed) && (
            <small role="status" aria-live="polite">
              {localeLoading ? t('web.locale_loading') : t('web.locale_load_failed')}
            </small>
          )}
          <div className={`device-dot ${apiOnline ? 'online' : 'offline'}`}>{apiLabel}</div>
        </div>
      </header>
      <dialog ref={signalsDialog} aria-label={t('nav.live')} className="signals-dialog"
        onClose={() => setSignalsOpen(false)}>
        {signalsOpen && <>
          <div className="signals-heading">
            <strong>{t('nav.live')}</strong>
            <button onClick={() => signalsDialog.current?.close()}>{t('workflow.action.back')}</button>
          </div>
          <Suspense fallback={<p>{t('workflow.live.starting')}</p>}>
            <LiveSeismicPanel preview={status?.acquisition?.preview} nodeLinks={status?.node_links}
              calibration={status?.workflow?.geophone_calibration} statusStale={!apiOnline} />
          </Suspense>
        </>}
      </dialog>

      <PowerBanner status={status} />
      <StorageUnavailableBanner status={status} />
      {continuationNotice !== null && continuationNotice.messageKey !== null && (
        <div className={continuationNotice.state === 'cancelled' ? 'console-notice' : 'console-error'} role={continuationNotice.state === 'cancelled' ? 'status' : 'alert'} data-testid="continuation-outcome" data-state={continuationNotice.state}>
          <span>{translate(locale, continuationNotice.messageKey as Parameters<typeof translate>[1], continuationNotice.params)}</span>
          <button className="secondary" onClick={() => setContinuationNotice(null)}>{t('calc.close')}</button>
        </div>
      )}

      {screen === 'dashboard' && (
        <DeviceDashboard
          status={status}
          objects={objects}
          error={pageError}
          onOpenObjects={() => setScreen('objects')}
          onOpenSensors={() => setScreen('sensors')}
          onOpenActiveObject={openActive}
          onRefresh={() => { void refreshObjects(); }}
        />
      )}

      {screen === 'objects' && (
        <ObjectsFeature
          status={status}
          statusStale={status !== null && linkError !== null}
          store={objects}
          sessions={sessions}
          selectedId={selectedId}
          preselectSessionId={preselectSessionId}
          onPreselectConsumed={() => setPreselectSessionId(null)}
          busy={busy}
          error={scanLaunchMessage ?? pageError}
          onReloadPage={reloadForScanner}
          onSelect={setSelectedId}
          onCreate={(name) => runControl('create_object', name ? { name } : {})}
          onActivate={async (id) => { await runControl('activate_object', { object_id: id }); }}
          onRename={async (id, name) => { await runControl('rename_object', { object_id: id, name }); }}
          onDelete={async (id) => {
            await runControl('delete_object', { object_id: id });
          }}
          onBindGps={async (id): Promise<PhoneLocationInput> => {
            const position = await capturePhoneLocation();
            const saved = await runControl('set_object_location', { object_id: id, ...position });
            if (!saved) throw TranslatedError.fromKey('console.error.phone_gps_not_saved');
            return position;
          }}
          onCable={async (id, podId, length) => {
            return runControl('set_object_cable_length', { object_id: id, pod_id: podId, length_m: length });
          }}
          onDefaultCable={async (podId, length) => {
            return runControl('set_default_cable_length', { pod_id: podId, length_m: length });
          }}
          onAcquisition={setPreview}
          onSampleRate={async (sampleRateHz) => {
            await runControl('set_sample_rate', { sample_rate_hz: sampleRateHz });
          }}
          onRecording={async (id, running) => {
            await runControl(running ? 'measurement_start' : 'measurement_stop', running ? { object_id: id } : {});
          }}
          onStartWorkflow={(id) => { setSelectedId(id); setScreen('workflow'); }}
          onOpenScanner={openScanner}
          onStartFreshScan={startFreshScan}
          scanLaunchLoading={scanPreparation === null || scanStarting}
        />
      )}

      {screen === 'sensors' && (
        <SensorsFeature
          status={status}
          object={selectedObject}
          error={pageError}
          statusStale={status !== null && linkError !== null}
          onCalibrateHeights={() => runControl('calibrate_heights')}
        />
      )}

      {screen === 'workflow' && (
        <WorkflowPanel
          status={status}
          statusStale={status !== null && linkError !== null}
          objectName={selectedObject?.name ?? null}
          sendCommand={(command, generation, location) => sendWorkflowCommand(command, generation, {}, location)}
          onRefreshStatus={refreshStatus}
          onWorkflowUpdate={(workflow) => {
            setStatus((current) => current === null ? current : { ...current, workflow });
          }}
          onOpenScanner={openScanner}
          onStartFreshScan={startFreshScan}
          scanLaunchLoading={scanPreparation === null}
          scanLaunchPending={scanStarting}
          scanLaunchError={scanLaunchMessage}
          onReloadPage={reloadForScanner}
          onAcquisition={setPreview}
          onSampleRate={async (sampleRateHz) => {
            await runControl('set_sample_rate', { sample_rate_hz: sampleRateHz });
          }}
          onOpenRecordings={(id, sessionId) => {
            setSelectedId(id);
            setPreselectSessionId(sessionId);
            setScreen('objects');
          }}
        />
      )}
    </main>
  );
}
