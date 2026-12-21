import { notifyLocalizationChanged } from '../domain/localizationUpdate';
import type { LocalizationJobStatus } from '../domain/localizationJob';
import { normalizeDeviceStatus, normalizeWorkflowStatus } from './deviceStatusSchema';
import { recordApiBoundaryCopy } from '../xr/scanCopyMetrics';
import type { ScanIdentity } from '../xr/scanIdentity';
import {
  normalizeSavedSeismicSnapshot,
  type DeviceStatus,
  type DeviceWorkflowStatus,
  type PhoneLocationInput,
  type SavedSeismicSnapshot,
  type NrfLogBadRequestReason,
  type NrfLogPage,
} from '../domain/device';

export const DEVICE_API_FAST_TIMEOUT_MS = 5000;
export const DEVICE_API_EXTENDED_TIMEOUT_MS = 12000;
export const DEVICE_API_CONTROL_TIMEOUT_MS = 12000;
export const DEVICE_API_SCAN_TIMEOUT_MS = 30000;
export const NORMAL_BEFORE_BULK_LIMIT = 4;

let normalBeforeBulkLimit = NORMAL_BEFORE_BULK_LIMIT;
let consecutiveNormalDispatches = 0;

export function setNormalBeforeBulkLimitForTests(limit: number): void {
  if (!Number.isInteger(limit) || limit < 1) throw new RangeError();
  normalBeforeBulkLimit = limit;
}

export type ApiRequestOwner = object;

export interface ApiRequestOptions {
  owner?: ApiRequestOwner;
  read?: boolean;
  preemptible?: boolean;
}

export interface ControlResult {
  ok: boolean;
  action: string;
  request_id?: number;
  pending?: boolean;
  dispatch_error?: number;
  object_id?: string;
  bytes?: number;
  id?: string;
  current_id?: string | null;
  error_class?: string;
  error?: string;
  outcome?: 'blocked_recording';
  busy_reason?: 'recording_active' | string;
}

export interface CalcMaterialPreset {
  id: string;
  propagation_speed_mps: number;
  propagation_speed_uncertainty_mps: number;
}

export interface CalcSettingsProfile {
  material: string;
  propagation_speed_mps: number;
  propagation_speed_uncertainty_mps: number;
  [field: string]: string | number | boolean | undefined;
}

export interface CalcProcessingSettings {
  [field: string]: string | number | boolean | undefined;
}

export interface CalcSettingsResponse {
  settings: CalcSettingsProfile | null;
  presets: CalcMaterialPreset[];
  standardProcessing: CalcProcessingSettings;
}

export interface SaveCalcSettingsPayload {
  material: string;
  propagation_speed_mps?: number;
  propagation_speed_uncertainty_mps?: number;
  [field: string]: unknown;
}

export type SaveCalcSettingsResult =
  | { ok: true }
  | { ok: false; error: string; httpStatus: number };

class ApiHttpError extends Error {
  constructor(readonly httpStatus: number, message: string, readonly responseBody?: unknown) {
    super(message);
    this.name = 'ApiHttpError';
  }
}

export class ScanStorageBlockedRecordingError extends Error {
  readonly outcome = 'blocked_recording' as const;
  readonly busy_reason = 'recording_active' as const;

  constructor() {
    super('Recording in progress — scan storage is paused');
    this.name = 'ScanStorageBlockedRecordingError';
  }
}

export class BulkTransferPreemptedError extends Error {
  constructor() {
    super('Bulk transfer paused for a critical control action. Retry when ready.');
    this.name = 'BulkTransferPreemptedError';
  }
}

export type ScanWriteOutcome = 'confirmed_not_committed' | 'unknown';

export class ControlOutcomeUnknownError extends Error {
  readonly outcome = 'unknown' as const;
  constructor(readonly detail: string = 'invalid_response') {
    super('CONTROL_OUTCOME_UNKNOWN');
    this.name = 'ControlOutcomeUnknownError';
  }
}

export class ScanWriteOutcomeError extends Error {
  constructor(
    readonly outcome: ScanWriteOutcome,
    message: string,
    readonly httpStatus?: number,
    readonly currentId: string | null = null,
  ) {
    super(message);
    this.name = 'ScanWriteOutcomeError';
  }
}

export class ApiRequestPreemptedError extends Error {
  readonly code = 'API_REQUEST_PREEMPTED' as const;

  constructor() {
    super();
    this.name = 'ApiRequestPreemptedError';
  }
}

export class ApiRequestOwnerRetiredError extends Error {
  readonly code = 'API_REQUEST_OWNER_RETIRED' as const;

  constructor() {
    super();
    this.name = 'ApiRequestOwnerRetiredError';
  }
}

export function isRequestCancellation(error: unknown): boolean {
  return error instanceof ApiRequestPreemptedError || error instanceof ApiRequestOwnerRetiredError;
}

export async function retryPreemptedRead<T>(operation: () => Promise<T>, maxRetries = 2): Promise<T> {
  let retries = 0;
  for (;;) {
    const pending = operation();
    try {
      return await pending;
    } catch (reason) {
      if (!(reason instanceof ApiRequestPreemptedError) || retries >= maxRetries) throw reason;
      retries += 1;
    }
  }
}

function recordingBlocked(body: unknown, status: number): boolean {
  return status === 409 && typeof body === 'object' && body !== null &&
    'busy_reason' in body && (body as { busy_reason?: unknown }).busy_reason === 'recording_active';
}

function parsedResponseBody(text: string): unknown {
  if (text.length === 0) return null;
  try { return JSON.parse(text) as unknown; }
  catch { return text; }
}

function blockedControlResult(body: unknown): ControlResult {
  const action = typeof body === 'object' && body !== null && 'action' in body
    ? String((body as { action: unknown }).action)
    : 'scan_save';
  return { ok: false, action, outcome: 'blocked_recording', busy_reason: 'recording_active' };
}

const statusRequests = new Map<string, Promise<DeviceStatus>>();
const ownerStatusRequests = new WeakMap<ApiRequestOwner, Map<string, Promise<DeviceStatus>>>();
let extendedStatusRequest: Promise<DeviceStatus> | null = null;
const ownerExtendedStatusRequests = new WeakMap<ApiRequestOwner, Promise<DeviceStatus>>();
let pendingApiRequests = 0;

type ApiRequestLane = 'critical' | 'normal' | 'bulk';

interface ApiRequestContext {
  controller: AbortController;
  preempted: boolean;
  preemptionKind: 'bulk' | 'read' | null;
  ownerRetired: boolean;
  timedOut: boolean;
  /** "METHOD /path" for the phone log, set by the request itself */
  label?: string;
  command?: string;
  bytes?: number;
  status?: number;
}

/** What the phone log learns of each finished request (clientDiagnostics decides what is worth a line). */
export interface DeviceApiOutcome {
  command?: string;
  reply?: string;
  request: string;
  lane: ApiRequestLane;
  outcome: 'ok' | 'failed' | 'timeout' | 'cancelled';
  durationMs: number;
  waitMs: number;
  status?: number;
  bytes?: number;
  error?: string;
}

let apiOutcomeObserver: ((outcome: DeviceApiOutcome) => void) | null = null;

export function setDeviceApiOutcomeObserver(observer: ((outcome: DeviceApiOutcome) => void) | null): void {
  apiOutcomeObserver = observer;
}

/* The path and the action, never the object, session or scan ids of the query. */
function requestLabel(method: string, url: string): string {
  const [path, query = ''] = url.split('?');
  const params = new URLSearchParams(query);
  const kept = ['scan', 'kind', 'job', 'cmd'].filter((key) => params.has(key)).map((key) => `${key}=${params.get(key)}`);
  return `${method} ${path}${kept.length > 0 ? `?${kept.join('&')}` : ''}`;
}

interface QueuedApiRequest {
  lane: ApiRequestLane;
  operation: (context: ApiRequestContext) => Promise<unknown>;
  resolve: (value: unknown) => void;
  reject: (reason: unknown) => void;
  isRead: boolean;
  preemptible: boolean;
  owner?: ApiRequestOwner;
  context?: ApiRequestContext;
  queuedAtMs: number;
}

type QueuedApiRequestOptions = ApiRequestOptions;

const apiRequestQueues: Record<ApiRequestLane, QueuedApiRequest[]> = {
  critical: [],
  normal: [],
  bulk: [],
};
let activeApiRequest: QueuedApiRequest | null = null;
const retiredRequestOwners = new WeakSet<ApiRequestOwner>();

export function createRequestOwner(): ApiRequestOwner {
  return Object.freeze({});
}

export function retireRequestOwner(owner: ApiRequestOwner): void {
  if (retiredRequestOwners.has(owner)) return;
  retiredRequestOwners.add(owner);

  for (const queue of Object.values(apiRequestQueues)) {
    for (let index = queue.length - 1; index >= 0; index -= 1) {
      const request = queue[index];
      if (request !== undefined && request.owner === owner && request.isRead) {
        queue.splice(index, 1);
        pendingApiRequests = Math.max(0, pendingApiRequests - 1);
        request.reject(new ApiRequestOwnerRetiredError());
      }
    }
  }

  const active = activeApiRequest;
  if (active !== null && active.owner === owner && active.preemptible && active.context !== undefined &&
      !active.context.timedOut && !active.context.controller.signal.aborted) {
    active.context.ownerRetired = true;
    active.context.controller.abort();
  }
  startNextApiRequest();
}

/* Keep safety and calibration controls out of the bulk transfer lane. */
const CRITICAL_CONTROL_ACTIONS = new Set([
  'measurement_start',
  'measurement_stop',
  'acquisition_start',
  'acquisition_stop',
  'set_sample_rate',
  'calibrate_heights',
  'workflow_command',
]);

function errorText(reason: unknown): string {
  return reason instanceof Error ? reason.message : String(reason);
}

function responseError(body: unknown, response: Response): string {
  if (typeof body === 'object' && body !== null && 'error' in body) {
    if ('error_class' in body && (body as { error_class?: unknown }).error_class === 'acquisition_unavailable') {
      return `Acquisition unavailable: ${String((body as { error: unknown }).error)}`;
    }
    return String((body as { error: unknown }).error);
  }
  if (typeof body === 'string' && body.trim().length > 0) return body.trim().slice(0, 240);
  return response.statusText || 'request failed';
}

export function isStorageAvailabilityError(reason: unknown): boolean {
  if (!(reason instanceof ApiHttpError) || reason.httpStatus !== 503) return false;
  const body = reason.responseBody;
  return typeof body === 'object' && body !== null &&
    (('storage_busy' in body && (body as { storage_busy?: unknown }).storage_busy === true) ||
     ('storage_unavailable' in body &&
      (body as { storage_unavailable?: unknown }).storage_unavailable === true));
}

/** A `storage_busy` 503: the SD-backed status cache is being rebuilt and the same read succeeds shortly. */
export function isStorageBusyError(reason: unknown): boolean {
  return isStorageAvailabilityError(reason) &&
    (reason as { responseBody: { storage_busy?: unknown } }).responseBody.storage_busy === true;
}

async function performJsonRequest<T>(
  url: string,
  context: ApiRequestContext,
  init: RequestInit = {},
  timeoutMs = DEVICE_API_FAST_TIMEOUT_MS,
  allowConflictResponse = false,
): Promise<T> {
  const method = (init.method ?? 'GET').toUpperCase();
  context.label = requestLabel(method, url);
  const timeout = globalThis.setTimeout(() => {
    context.timedOut = true;
    context.controller.abort();
  }, timeoutMs);

  try {
    let response: Response;
    let text: string;
    try {
      response = await fetch(url, {
        cache: 'no-store',
        credentials: 'same-origin',
        ...init,
        signal: context.controller.signal,
        headers: {
          Accept: 'application/json',
          ...(init.body === undefined ? {} : { 'Content-Type': 'application/json' }),
          ...(init.headers ?? {}),
        },
      });
      context.status = response.status;
      text = await response.text();
      // Buffered reads may still resolve after abort. Preserve acknowledgements of writes.
      if (method === 'GET' && context.timedOut) throw new Error('late API read');
    }
    catch (reason) {
      if (context.ownerRetired) throw new ApiRequestOwnerRetiredError();
      if (context.preemptionKind === 'read') throw new ApiRequestPreemptedError();
      if (context.timedOut) {
        throw new Error(`ESP API timeout (${method} ${url}, ${timeoutMs} ms)`);
      }
      throw new Error(`ESP API network error (${method} ${url}): ${errorText(reason)}`);
    }

    let body: unknown = null;
    if (text.length > 0) {
      try {
        body = JSON.parse(text);
      }
      catch {
        body = text;
      }
    }

    if (!response.ok && !(allowConflictResponse && response.status === 409)) {
      if (recordingBlocked(body, response.status)) throw new ScanStorageBlockedRecordingError();
      throw new ApiHttpError(response.status, `ESP API ${response.status} ${method} ${url}: ${responseError(body, response)}`, body);
    }

    return body as T;
  }
  finally {
    globalThis.clearTimeout(timeout);
  }
}

function nextApiRequest(): QueuedApiRequest | undefined {
  if (apiRequestQueues.normal.length === 0) consecutiveNormalDispatches = 0;
  const critical = apiRequestQueues.critical.shift();
  if (critical !== undefined) return critical;

  if (apiRequestQueues.normal.length === 0) {
    return apiRequestQueues.bulk.shift();
  }
  if (apiRequestQueues.bulk.length > 0 && consecutiveNormalDispatches >= normalBeforeBulkLimit) {
    consecutiveNormalDispatches = 0;
    return apiRequestQueues.bulk.shift();
  }

  consecutiveNormalDispatches += 1;
  return apiRequestQueues.normal.shift();
}

function startNextApiRequest(): void {
  if (activeApiRequest !== null) return;
  const request = nextApiRequest();
  if (request === undefined) return;

  const context: ApiRequestContext = {
    controller: new AbortController(),
    preempted: false,
    preemptionKind: null,
    ownerRetired: false,
    timedOut: false,
  };
  request.context = context;
  activeApiRequest = request;
  const startedAtMs = Date.now();

  const finish = (fulfilled: boolean, value: unknown): void => {
    pendingApiRequests = Math.max(0, pendingApiRequests - 1);
    activeApiRequest = null;
    if (apiOutcomeObserver !== null) {
      const cancelled = context.ownerRetired || context.preempted;
      try {
        apiOutcomeObserver({
          ...(context.command ? { command: context.command, reply: fulfilled && isRecord(value)
            ? (value.ok ? 'ok' : String(value.reason)) : 'unknown' } : {}),
          request: context.label ?? 'request', lane: request.lane,
          outcome: cancelled ? 'cancelled' : fulfilled ? 'ok' : context.timedOut ? 'timeout' : 'failed',
          durationMs: Date.now() - startedAtMs, waitMs: startedAtMs - request.queuedAtMs,
          ...(context.status === undefined ? {} : { status: context.status }),
          ...(context.bytes === undefined ? {} : { bytes: context.bytes }),
          ...(fulfilled || cancelled ? {} : { error: errorText(value).replace(/\?[^\s)]*/g, '') }),
        });
      } catch { /* the log never breaks a request */ }
    }
    if (context.ownerRetired ||
        (request.isRead && request.owner !== undefined && retiredRequestOwners.has(request.owner))) {
      request.reject(new ApiRequestOwnerRetiredError());
    } else if (context.preempted && context.preemptionKind === 'read') {
      request.reject(new ApiRequestPreemptedError());
    } else if (context.preempted) {
      request.reject(new BulkTransferPreemptedError());
    } else if (fulfilled) {
      request.resolve(value);
    } else {
      request.reject(value);
    }
    startNextApiRequest();
  };

  try {
    void request.operation(context).then(
      (value) => finish(true, value),
      (reason) => finish(false, reason),
    );
  } catch (reason) {
    finish(false, reason);
  }
}

function queuedApiRequest<T>(
  operation: (context: ApiRequestContext) => Promise<T>,
  lane: ApiRequestLane = 'normal',
  options: QueuedApiRequestOptions = {},
): Promise<T> {
  if (options.owner !== undefined && retiredRequestOwners.has(options.owner)) {
    return Promise.reject(new ApiRequestOwnerRetiredError());
  }

  /*
   * ESP-IDF's HTTPS server executes application handlers serially. Opening a
   * second fetch while the first request is doing an SD write only starts a
   * second TLS/socket timeout; it cannot make the ESP finish sooner. Keep JSON,
   * seismic and binary scan transfers behind the same browser-side gate.
   */
  pendingApiRequests += 1;

  return new Promise<T>((resolve, reject) => {
    const request: QueuedApiRequest = {
      lane,
      operation,
      resolve: (value) => resolve(value as T),
      reject,
      isRead: options.read ?? false,
      preemptible: options.preemptible ?? false,
      owner: options.owner,
      queuedAtMs: Date.now(),
    };
    apiRequestQueues[lane].push(request);

    const active = activeApiRequest;
    const context = active?.context;
    if (lane === 'critical' && active?.lane === 'bulk' && context !== undefined &&
        !context.timedOut && !context.controller.signal.aborted) {
      context.preempted = true;
      context.preemptionKind = 'bulk';
      context.controller.abort();
    } else if (lane === 'critical' && active !== null && active.lane !== 'critical' && active.preemptible &&
        context !== undefined && !context.timedOut && !context.controller.signal.aborted) {
      context.preempted = true;
      context.preemptionKind = 'read';
      context.controller.abort();
    }
    startNextApiRequest();
  });
}

function jsonRequest<T>(
  url: string,
  init: RequestInit = {},
  timeoutMs = DEVICE_API_FAST_TIMEOUT_MS,
  lane: ApiRequestLane = 'normal',
  options: ApiRequestOptions = {},
): Promise<T> {
  const method = (init.method ?? 'GET').toUpperCase();
  const read = options.read ?? method === 'GET';
  const preemptible = read && (options.preemptible ?? true);
  return queuedApiRequest((context) => performJsonRequest<T>(url, context, init, timeoutMs), lane, {
    ...options,
    read,
    preemptible,
  });
}

export type ScanStoreKind = 'scan' | 'occupancy' | 'preview' | 'registration' | 'tags';

function scanControlUrl(
  action: 'save' | 'load' | 'delete' | 'info',
  objectId: string,
  sessionId: string,
  kind: ScanStoreKind = 'scan',
  scanId?: string,
  scanSha256?: string,
): string {
  const query = new URLSearchParams({ scan: action, object_id: objectId, session_id: sessionId });
  if (kind !== 'scan') query.set('kind', kind);
  if (scanId !== undefined && (kind === 'occupancy' || kind === 'preview')) query.set('scan_id', scanId);
  /* The strong binding (issue #34): the ESP32 compares it with the SHA-256 of the scan it holds; a client that sends none is bound by CRC32 only. */
  if (scanSha256 !== undefined && (kind === 'occupancy' || kind === 'preview' || kind === 'registration' || kind === 'tags')) query.set('scan_sha', scanSha256);
  return `/api/control?${query.toString()}`;
}

async function performScanSave(
  objectId: string,
  sessionId: string,
  artifact: Uint8Array,
  context: ApiRequestContext,
  kind: ScanStoreKind = 'scan',
  scanId?: string,
  scanSha256?: string,
): Promise<ControlResult> {
  const url = scanControlUrl('save', objectId, sessionId, kind, scanId, scanSha256);
  context.label = requestLabel('POST', url);
  context.bytes = artifact.byteLength;
  const timeout = globalThis.setTimeout(() => {
    context.timedOut = true;
    context.controller.abort();
  }, DEVICE_API_SCAN_TIMEOUT_MS);
  try {
    let response: Response;
    let text: string;
    try {
      const canUseArtifactBuffer = artifact.byteOffset === 0 &&
        artifact.byteLength === artifact.buffer.byteLength && artifact.buffer instanceof ArrayBuffer;
      const body: ArrayBuffer = canUseArtifactBuffer ? artifact.buffer as ArrayBuffer : artifact.slice().buffer as ArrayBuffer;
      if (!canUseArtifactBuffer) recordApiBoundaryCopy(artifact.byteLength);
      response = await fetch(url, {
        method: 'POST',
        cache: 'no-store',
        credentials: 'same-origin',
        signal: context.controller.signal,
        headers: {
          Accept: 'application/json',
          'Content-Type': kind === 'registration' || kind === 'tags' ? 'application/json; charset=utf-8' : 'application/octet-stream',
        },
        body,
      });
      context.status = response.status;
    }
    catch (reason) {
      if (context.timedOut) {
        throw new ScanWriteOutcomeError('unknown', `ESP scan save timeout (${DEVICE_API_SCAN_TIMEOUT_MS} ms)`);
      }
      throw new ScanWriteOutcomeError('unknown', `ESP scan save network error: ${errorText(reason)}`);
    }
    try {
      text = await response.text();
    } catch (reason) {
      if (!response.ok) {
        throw new ScanWriteOutcomeError(
          'confirmed_not_committed',
          `ESP scan save ${response.status}: response body unavailable`,
          response.status,
        );
      }
      throw new ScanWriteOutcomeError('unknown', `ESP scan save response body error: ${errorText(reason)}`);
    }

    const body = parsedResponseBody(text);
    if (!response.ok) {
      if (recordingBlocked(body, response.status)) return blockedControlResult(body);
      const currentId = typeof body === 'object' && body !== null && 'current_id' in body &&
        typeof (body as { current_id?: unknown }).current_id === 'string'
        ? (body as { current_id: string }).current_id
        : null;
      throw new ScanWriteOutcomeError(
        'confirmed_not_committed',
        `ESP scan save ${response.status}: ${responseError(body, response)}`,
        response.status,
        currentId,
      );
    }
    if (typeof body !== 'object' || body === null || !('ok' in body)) {
      throw new ScanWriteOutcomeError('unknown', 'ESP scan save response was unreadable.');
    }
    if ((body as { ok?: unknown }).ok === false) {
      throw new ScanWriteOutcomeError('confirmed_not_committed', `ESP scan save was rejected: ${responseError(body, response)}`);
    }
    if ((body as { ok?: unknown }).ok !== true) {
      throw new ScanWriteOutcomeError('unknown', 'ESP scan save response did not confirm the write.');
    }
    return body as ControlResult;
  }
  finally {
    globalThis.clearTimeout(timeout);
  }
}

async function performScanLoad(
  objectId: string,
  sessionId: string,
  context: ApiRequestContext,
  kind: ScanStoreKind = 'scan',
): Promise<Uint8Array | null> {
  const url = scanControlUrl('load', objectId, sessionId, kind);
  context.label = requestLabel('POST', url);
  const timeout = globalThis.setTimeout(() => {
    context.timedOut = true;
    context.controller.abort();
  }, DEVICE_API_SCAN_TIMEOUT_MS);
  try {
    let response: Response;
    try {
      response = await fetch(url, {
        method: 'POST',
        cache: 'no-store',
        credentials: 'same-origin',
        signal: context.controller.signal,
        headers: { Accept: 'application/octet-stream' },
      });
      context.status = response.status;
      // Fetch resolves at headers. The body can still time out or disconnect.
      if (context.timedOut) throw new Error('late scan headers');
      if (response.ok) {
        const bytes = new Uint8Array(await response.arrayBuffer());
        if (context.timedOut) throw new Error('late scan body');
        // HTTP/2 can end a stream early without rejecting arrayBuffer().
        // For compressed responses Content-Length describes the encoded bytes.
        const length = response.headers.get('Content-Length');
        if (length !== null && !response.headers.has('Content-Encoding') && bytes.length !== Number(length)) {
          throw new Error('incomplete scan');
        }
        context.bytes = bytes.length;
        return bytes;
      }
    }
    catch (reason) {
      if (context.timedOut) throw new Error(`ESP scan load timeout (${DEVICE_API_SCAN_TIMEOUT_MS} ms)`);
      throw new Error(`ESP scan load network error: ${errorText(reason)}`);
    }

    if (response.status === 404) return null;
    const text = await response.text();
    const body = parsedResponseBody(text);
    if (recordingBlocked(body, response.status)) throw new ScanStorageBlockedRecordingError();
    throw new Error(`ESP scan load ${response.status}: ${responseError(body, response)}`);
  }
  finally {
    globalThis.clearTimeout(timeout);
  }
}

export function deviceApiHasPendingRequest(): boolean {
  return pendingApiRequests > 0;
}

export function fetchDeviceStatus(
  includeObjects = false,
  sessionsObjectId?: string | null,
  options: ApiRequestOptions = {},
): Promise<DeviceStatus> {
  const owner = options.owner;
  const coalesce = owner !== undefined || options.preemptible === undefined;
  let requests = statusRequests;
  if (owner !== undefined) {
    const existingRequests = ownerStatusRequests.get(owner);
    requests = existingRequests ?? new Map<string, Promise<DeviceStatus>>();
    if (existingRequests === undefined) ownerStatusRequests.set(owner, requests);
  }
  /* An extended response is a strict superset of the fast RAM status. */
  const extendedRequest = owner === undefined
    ? extendedStatusRequest
    : ownerExtendedStatusRequests.get(owner) ?? null;
  if (coalesce && !includeObjects && !sessionsObjectId && extendedRequest !== null) {
    return extendedRequest;
  }

  const query = new URLSearchParams();
  if (includeObjects) query.set('objects', '1');
  if (sessionsObjectId) query.set('sessions', sessionsObjectId);
  const suffix = query.size > 0 ? `?${query.toString()}` : '';
  const url = `/api/status${suffix}`;

  const existing = coalesce ? requests.get(url) : undefined;
  if (existing !== undefined) return existing;

  const extended = includeObjects || Boolean(sessionsObjectId);
  const timeoutMs = extended ? DEVICE_API_EXTENDED_TIMEOUT_MS : DEVICE_API_FAST_TIMEOUT_MS;

  const rawRequest = jsonRequest<unknown>(url, {}, timeoutMs, 'normal', options).then(normalizeDeviceStatus);
  if (!coalesce) return rawRequest;

  let request: Promise<DeviceStatus>;
  request = rawRequest.then(
    (value) => {
      if (requests.get(url) === request) requests.delete(url);
      if (owner === undefined) {
        if (extendedStatusRequest === request) extendedStatusRequest = null;
      } else if (ownerExtendedStatusRequests.get(owner) === request) {
        ownerExtendedStatusRequests.delete(owner);
      }
      return value;
    },
    (reason) => {
      if (requests.get(url) === request) requests.delete(url);
      if (owner === undefined) {
        if (extendedStatusRequest === request) extendedStatusRequest = null;
      } else if (ownerExtendedStatusRequests.get(owner) === request) {
        ownerExtendedStatusRequests.delete(owner);
      }
      throw reason;
    },
  );
  requests.set(url, request);
  if (extended) {
    if (owner === undefined) extendedStatusRequest = request;
    else ownerExtendedStatusRequests.set(owner, request);
  }
  return request;
}

export type FetchNrfLogsResult =
  | { ok: true; value: NrfLogPage }
  | { ok: false; kind: 'bad_request'; reason: NrfLogBadRequestReason }
  | { ok: false; kind: 'network_error'; error: string };

function isU32(value: unknown): value is number {
  return Number.isInteger(value) && (value as number) >= 0 && (value as number) <= 0xffff_ffff;
}

function isNrfLogBadRequestReason(value: unknown): value is NrfLogBadRequestReason {
  return value === 'bad_node' || value === 'bad_limit' || value === 'bad_token';
}

function isNrfLogPage(value: unknown, expectedNode: string): value is NrfLogPage {
  const expectedChannel = expectedNode === 'main' ? null : Number(expectedNode.slice('remote'.length));
  if (!isRecord(value) || value.ok !== true || value.node !== expectedNode || value.channel !== expectedChannel ||
      !(value.node === 'main' || /^remote[0-7]$/.test(String(value.node))) ||
      !(value.channel === null || (isU32(value.channel) && value.channel <= 7)) ||
      !Array.isArray(value.records) ||
      !(value.next_token === null || typeof value.next_token === 'string') ||
      typeof value.reset !== 'boolean' || typeof value.logs_unsupported !== 'boolean' ||
      !(value.boot_id === null || isU32(value.boot_id)) || !isRecord(value.counters)) return false;

  const counters = value.counters;
  if (!isU32(counters.overwritten_total) || !isU32(counters.lost_internal_total) ||
      !isU32(counters.wire_gap_total) || !isU32(counters.local_drop_total)) return false;

  return value.records.every((record: unknown) => isRecord(record) &&
    typeof record.token === 'string' && isU32(record.boot_id) && isU32(record.seq) &&
    isU32(record.uptime_ms) && isU32(record.esp_rx_uptime_ms) &&
    Number.isInteger(record.event_id) && (record.event_id as number) >= 0 && (record.event_id as number) <= 0xffff &&
    Number.isInteger(record.severity) && (record.severity as number) >= 0 && (record.severity as number) <= 4 &&
    Number.isInteger(record.subsystem) && (record.subsystem as number) >= 0 && (record.subsystem as number) <= 0xff &&
    isU32(record.arg0) && isU32(record.arg1));
}

/** The after cursor is opaque; it is only encoded as a query value and returned unchanged by the server. */
export async function fetchNrfLogs(
  node: string,
  afterToken?: string,
  limit = 50,
  options: ApiRequestOptions = {},
): Promise<FetchNrfLogsResult> {
  const query = new URLSearchParams({ node, limit: String(limit) });
  if (afterToken !== undefined) query.set('after', afterToken);

  try {
    const value = await jsonRequest<unknown>(`/api/nrf/logs?${query.toString()}`, {}, DEVICE_API_FAST_TIMEOUT_MS, 'normal', options);
    if (isRecord(value) && value.ok === false && isNrfLogBadRequestReason(value.reason)) {
      return { ok: false, kind: 'bad_request', reason: value.reason };
    }
    return isNrfLogPage(value, node)
      ? { ok: true, value }
      : { ok: false, kind: 'network_error', error: 'invalid_response' };
  } catch (reason) {
    if (reason instanceof ApiRequestPreemptedError || reason instanceof ApiRequestOwnerRetiredError) throw reason;
    if (reason instanceof ApiHttpError && reason.httpStatus === 400 &&
        isRecord(reason.responseBody) && isNrfLogBadRequestReason(reason.responseBody.reason)) {
      return { ok: false, kind: 'bad_request', reason: reason.responseBody.reason };
    }
    return { ok: false, kind: 'network_error', error: errorText(reason) };
  }
}

function normalizeControlResult(raw: unknown, action: string): ControlResult {
  if (!isRecord(raw) || typeof raw.ok !== 'boolean' || raw.action !== action)
    throw new ControlOutcomeUnknownError();
  for (const key of ['pending', 'accepted', 'running', 'completed', 'rejected'])
    if (raw[key] !== undefined && typeof raw[key] !== 'boolean') throw new ControlOutcomeUnknownError();
  for (const key of ['object_id', 'id', 'error_class', 'error', 'outcome', 'busy_reason'])
    if (raw[key] !== undefined && typeof raw[key] !== 'string') throw new ControlOutcomeUnknownError();
  if (raw.current_id !== undefined && raw.current_id !== null && typeof raw.current_id !== 'string')
    throw new ControlOutcomeUnknownError();
  for (const key of ['request_id', 'bytes', 'dispatch_error'])
    if (raw[key] !== undefined && (typeof raw[key] !== 'number' || !Number.isSafeInteger(raw[key])))
      throw new ControlOutcomeUnknownError();
  if ((raw.request_id !== undefined && !isU32(raw.request_id)) ||
      (typeof raw.bytes === 'number' && raw.bytes < 0) ||
      (raw.ok && (raw.rejected === true || raw.accepted === false)) ||
      (raw.completed === true && (raw.pending === true || raw.running === true)))
    throw new ControlOutcomeUnknownError();
  return raw as unknown as ControlResult;
}

export async function sendControl(
  action: string,
  payload: Record<string, unknown> = {},
  options: ApiRequestOptions = {},
): Promise<ControlResult> {
  try {
    const raw = await jsonRequest<unknown>('/api/control', {
      method: 'POST',
      body: JSON.stringify({ ...payload, action }),
    }, DEVICE_API_CONTROL_TIMEOUT_MS, CRITICAL_CONTROL_ACTIONS.has(action) ? 'critical' : 'normal', options);
    return normalizeControlResult(raw, action);
  } catch (reason) {
    if (reason instanceof ApiHttpError || reason instanceof ScanStorageBlockedRecordingError || isRequestCancellation(reason)) throw reason;
    throw reason instanceof ControlOutcomeUnknownError ? reason : new ControlOutcomeUnknownError(errorText(reason));
  }
}

export function fetchLayoutPage(objectId:string, cursor:number, options:ApiRequestOptions): Promise<unknown> {
  const query = new URLSearchParams({ job: 'layouts', object_id: objectId });
  if (cursor) query.set('revision', String(cursor));
  return jsonRequest<unknown>('/api/localization/runs?' + query.toString(), {},
    DEVICE_API_EXTENDED_TIMEOUT_MS, 'normal', options);
}

export function getCalcSettings(objectId: string, options: ApiRequestOptions = {}): Promise<CalcSettingsResponse> {
  const query = new URLSearchParams({ job: 'settings', object_id: objectId });
  return jsonRequest<{
    ok: boolean;
    settings: CalcSettingsProfile | null;
    presets: CalcMaterialPreset[];
    standard_processing: CalcProcessingSettings;
  }>('/api/localization/runs?' + query.toString(), {}, DEVICE_API_EXTENDED_TIMEOUT_MS, 'normal', options).then((response) => ({
    settings: response.settings,
    presets: response.presets,
    standardProcessing: response.standard_processing,
  }));
}

export async function saveCalcSettings(
  objectId: string,
  payload: SaveCalcSettingsPayload,
  options: ApiRequestOptions = {},
): Promise<SaveCalcSettingsResult> {
  try {
    const result = await jsonRequest<ControlResult>('/api/control', {
      method: 'POST',
      body: JSON.stringify({ action: 'save_calc_settings', object_id: objectId, ...payload }),
    }, DEVICE_API_CONTROL_TIMEOUT_MS, 'normal', options);
    return result.ok
      ? { ok: true }
      : { ok: false, error: result.error ?? 'save_calc_settings failed', httpStatus: 200 };
  } catch (reason) {
    return {
      ok: false,
      error: errorText(reason),
      httpStatus: reason instanceof ApiHttpError ? reason.httpStatus : 0,
    };
  }
}

export type WorkflowCommandResult =
  | { ok: true; workflow: DeviceWorkflowStatus }
  | { ok: false; reason: 'stale' | 'not_allowed' }
  | { ok: false; reason: 'error'; message: string }
  | { ok: false; reason: 'unknown_outcome' };

export function isRecord(value: unknown): value is Record<string, unknown> {
  return typeof value === 'object' && value !== null;
}

export interface ManualDistanceInput {
  node_a: number;
  node_b: number;
  distance_mm: number;
  ranging_started_at_ms: number;
  ranging_updated_at_ms: number;
}

export function sendWorkflowCommand(
  command: string,
  generation: number,
  options: ApiRequestOptions = {},
  location?: PhoneLocationInput,
  distance?: ManualDistanceInput | {
    layout_object: string; layout_revision?: number; layout_source: 'MANUAL_CAL' | 'APRILTAG_LAYOUT'; layout_mm: number[];
    ranging_started_at_ms: number; ranging_updated_at_ms: number;
  },
): Promise<WorkflowCommandResult> {
  const request = queuedApiRequest<WorkflowCommandResult>(async (context) => {
    const gpsPayload = location === undefined ? {} : {
      latitude: location.latitude,
      longitude: location.longitude,
      accuracy_m: location.accuracy_m,
      captured_at_ms: location.captured_at_ms,
      ...(location.altitude_m === null ? {} : { altitude_m: location.altitude_m }),
      ...(location.altitude_accuracy_m === null ? {} : { altitude_accuracy_m: location.altitude_accuracy_m }),
    };
    context.command = command;
    const body = await performJsonRequest<unknown>('/api/control', context, {
      method: 'POST',
      body: JSON.stringify({ action: 'workflow_command', command, generation, ...gpsPayload, ...distance }),
    }, DEVICE_API_CONTROL_TIMEOUT_MS, true);

    if (isRecord(body) && body.ok === true && isRecord(body.workflow)) {
      return { ok: true, workflow: normalizeWorkflowStatus(body.workflow) };
    }
    if (isRecord(body) && body.ok === false &&
        (body.reason === 'stale' || body.reason === 'not_allowed')) {
      return { ok: false, reason: body.reason };
    }
    throw new ControlOutcomeUnknownError();
  }, 'critical', { ...options, preemptible: false });

  return request.catch((reason: unknown): WorkflowCommandResult =>
    reason instanceof ApiHttpError || isRequestCancellation(reason)
      ? { ok: false, reason: 'error', message: errorText(reason) }
      : { ok: false, reason: 'unknown_outcome' });
}

const phoneScanStore = () => import('../xr/phoneScanStore');

export function saveObjectScanArtifact(objectId: string, sessionId: string, artifact: Uint8Array, identity?: ScanIdentity): Promise<ControlResult> {
  return queuedApiRequest(async context => {
    let wire = artifact;
    // GXRSCAN1 has a mandatory 20-byte fixed header. Older opaque control
    // payloads below that size cannot carry a point cloud.
    if (artifact.length >= 20) {
      const { isCloud, retainCloud } = await phoneScanStore();
      if (!isCloud(artifact)) throw new ScanWriteOutcomeError('confirmed_not_committed', 'invalid_cloud');
      try {
        wire = await retainCloud(objectId, artifact, identity);
      } catch {
        throw new ScanWriteOutcomeError('confirmed_not_committed', 'phone_storage');
      }
    }
    if (wire.byteLength > 52) throw new ScanWriteOutcomeError('confirmed_not_committed', 'invalid_cloud');
    return performScanSave(objectId, sessionId, wire, context);
  }, 'bulk');
}

/**
 * MAX-162: the compact FREE/OCCUPIED occupancy artifact derived from the
 * session's saved scan, stored beside it (deleted together with the scan).
 */
export function saveSessionOccupancyArtifact(
  objectId: string,
  sessionId: string,
  artifact: Uint8Array,
  scanId?: string,
  scanSha256?: string,
): Promise<ControlResult> {
  return queuedApiRequest((context) => performScanSave(objectId, sessionId, artifact, context, 'occupancy', scanId, scanSha256), 'bulk');
}

/** MAX-24/MAX-187: bounded surface-voxel preview for the ESP32 TFT. */
export function saveSessionPreviewArtifact(
  objectId: string,
  sessionId: string,
  artifact: Uint8Array,
  scanId?: string,
  scanSha256?: string,
): Promise<ControlResult> {
  return queuedApiRequest((context) => performScanSave(objectId, sessionId, artifact, context, 'preview', scanId, scanSha256), 'bulk');
}

export function saveSessionRegistration(objectId: string, sessionId: string, json: string, scanSha256?: string): Promise<ControlResult> {
  return queuedApiRequest((context) => performScanSave(objectId, sessionId, new TextEncoder().encode(json), context, 'registration', undefined, scanSha256), 'bulk');
}

export function loadSessionRegistration(objectId: string, sessionId: string): Promise<string | null> {
  return queuedApiRequest(async (context) => {
    const bytes = await performScanLoad(objectId, sessionId, context, 'registration');
    return bytes === null ? null : new TextDecoder().decode(bytes);
  }, 'bulk');
}

/** The tag-derived sensor layout (tag-positions-v1.json), computed on the phone and stored beside the session's other artifacts. */
export function saveSessionTagPositions(objectId: string, sessionId: string, json: string, scanSha256?: string): Promise<ControlResult> {
  return queuedApiRequest((context) => performScanSave(objectId, sessionId, new TextEncoder().encode(json), context, 'tags', undefined, scanSha256), 'bulk');
}

export function loadSessionTagPositions(objectId: string, sessionId: string): Promise<string | null> {
  return queuedApiRequest(async (context) => {
    const bytes = await performScanLoad(objectId, sessionId, context, 'tags');
    return bytes === null ? null : new TextDecoder().decode(bytes);
  }, 'bulk');
}

export function deleteSessionTagPositions(objectId: string, sessionId: string): Promise<ControlResult> {
  return queuedApiRequest((context) => performJsonRequest<ControlResult>(
    scanControlUrl('delete', objectId, sessionId, 'tags'),
    context,
    { method: 'POST' },
    DEVICE_API_EXTENDED_TIMEOUT_MS,
  ), 'bulk');
}

export function deleteSessionRegistration(objectId: string, sessionId: string): Promise<ControlResult> {
  return queuedApiRequest((context) => performJsonRequest<ControlResult>(
    scanControlUrl('delete', objectId, sessionId, 'registration'),
    context,
    { method: 'POST' },
    DEVICE_API_EXTENDED_TIMEOUT_MS,
  ), 'bulk');
}

export function loadObjectScanArtifact(objectId: string, sessionId: string): Promise<Uint8Array | null> {
  return queuedApiRequest(async context => {
    const artifact = await performScanLoad(objectId, sessionId, context);
    return artifact?.length === 52 ? (await phoneScanStore()).resolveCloud(objectId, artifact) : artifact;
  }, 'bulk');
}

export function loadSessionPreviewArtifact(objectId: string, sessionId: string): Promise<Uint8Array | null> {
  return queuedApiRequest((context) => performScanLoad(objectId, sessionId, context, 'preview'), 'bulk');
}

export function loadSessionOccupancyArtifact(objectId: string, sessionId: string): Promise<Uint8Array | null> {
  return queuedApiRequest((context) => performScanLoad(objectId, sessionId, context, 'occupancy'), 'bulk');
}

export interface ScanArtifactInfo {
  present: boolean;
  bytes: number;
  id?: string | null;
  sourceId?: string | null;
}

/** MAX-169: presence/size of a session's scan (or occupancy) without downloading it. */
export async function fetchScanInfo(objectId: string, sessionId: string, kind: ScanStoreKind = 'scan'): Promise<ScanArtifactInfo> {
  try {
    const result = await jsonRequest<{ ok: boolean; bytes?: number; id?: unknown; source_id?: unknown; error?: string }>(
      scanControlUrl('info', objectId, sessionId, kind),
      { method: 'POST' },
      DEVICE_API_EXTENDED_TIMEOUT_MS,
      'normal',
      { read: true },
    );
    if (result.ok) return {
      present: true,
      bytes: result.bytes ?? 0,
      id: typeof result.id === 'string' ? result.id : null,
      sourceId: typeof result.source_id === 'string' ? result.source_id : null,
    };
    if (result.error === 'ESP_ERR_NOT_FOUND') return { present: false, bytes: 0, id: null, sourceId: null };
    throw new Error(result.error ?? 'scan info failed');
  }
  catch (reason) {
    const text = reason instanceof Error ? reason.message : String(reason);
    if (text.includes('ESP API 404') || text.includes('ESP_ERR_NOT_FOUND')) return { present: false, bytes: 0, id: null, sourceId: null };
    throw reason;
  }
}

export function deleteObjectScanArtifact(objectId: string, sessionId: string): Promise<ControlResult> {
  return jsonRequest<ControlResult>(scanControlUrl('delete', objectId, sessionId), {
    method: 'POST',
  }, DEVICE_API_SCAN_TIMEOUT_MS, 'bulk');
}

export function requestLiveWindow(query: URLSearchParams, options: ApiRequestOptions): Promise<unknown> {
  return jsonRequest(`/api/seismic?${query.toString()}`, {}, DEVICE_API_FAST_TIMEOUT_MS, 'normal', options);
}

export interface SavedSeismicRequestOptions {
  startFrame?: number;
  frameCount?: number;
  points?: number;
  owner?: ApiRequestOwner;
}

export function fetchSavedSeismicSession(
  objectId: string,
  sessionId: string,
  options: SavedSeismicRequestOptions = {},
): Promise<SavedSeismicSnapshot> {
  if (objectId.trim().length === 0 || sessionId.trim().length === 0) {
    return Promise.reject(new Error('Saved seismic object and session are required.'));
  }

  const query = new URLSearchParams({
    object_id: objectId,
    session_id: sessionId,
  });
  if (options.startFrame !== undefined) {
    query.set('start_frame', String(Math.max(0, Math.floor(options.startFrame))));
  }
  if (options.frameCount !== undefined) {
    query.set('frame_count', String(Math.max(0, Math.floor(options.frameCount))));
  }
  if (options.points !== undefined) {
    const bounded = Math.max(16, Math.min(1200, Math.round(options.points)));
    query.set('points', String(bounded));
  }

  return jsonRequest<unknown>(
    `/api/seismic/session?${query.toString()}`,
    {},
    DEVICE_API_EXTENDED_TIMEOUT_MS,
    'bulk',
    options,
  ).then(normalizeSavedSeismicSnapshot);
}

export interface LocalizationRunPosition {
  x_m: number;
  y_m: number;
  z_m: number;
}

/** Posterior region of a Bayesian run (sensor frame, metres). */
export interface LocalizationRunUncertainty {
  /** Per-axis posterior standard deviations. */
  std_m: LocalizationRunPosition;
  /** Probability held by the credible region, e.g. 0.9. */
  credible_level: number;
  /** Region size: volume for a 3D search, area for a planar one (the other is 0). */
  credible_volume_m3: number;
  credible_area_m2: number;
  credible_min: LocalizationRunPosition;
  credible_max: LocalizationRunPosition;
  /** >= 1: every sigma was scaled by this because the fit's chi-square showed them too small. */
  sigma_inflation?: number;
}

export type LocalizationDeterminability = 'not_applicable' | 'determined' | 'not_computed_planar' | 'not_determinable';

export const LOCALIZATION_FAR_STATUSES = ['none', 'not_started', 'interrupted', 'completed', 'failed'] as const;
export type LocalizationFarStatus = (typeof LOCALIZATION_FAR_STATUSES)[number];

/**
 * Issue #50: where a run searched and what the data can tell about its position. The volume extends beyond the scanned envelope (or the sensors);
 * its added space is unobserved, never measured material.
 */
export interface LocalizationRunSearch {
  volume: 'none' | 'scan_envelope' | 'sensors';
  horizontal_m: number;
  below_m: number;
  /** This method searched the volume, not only near the sensors. */
  far_pass: boolean;
  from_far_pass: boolean;
  /** Another position explains the same data about as well. */
  ambiguous: boolean;
  at_boundary: boolean;
  depth: LocalizationDeterminability;
  range: LocalizationDeterminability;
  /** Independent XYZ coordinate bounds per sensor, absent on older results. */
  sensor_axis_mm?: 150 | 500;
  within_2m3?: boolean;
  /** How this method's extended search ended; absent in records written before it. */
  far_status?: LocalizationFarStatus;
}

export type LocalizationVelocityRangeSource = 'unknown' | 'preset' | 'user' | 'scalar_derived' | 'measured_reserved';
export type LocalizationVelocityStatus = 'unknown' | 'not_applicable' | 'ok' | 'at_bound' | 'inconsistent';
export type LocalizationRunTerminalStatus =
  | 'none'
  | 'iteration_limit'
  | 'time_budget_skipped'
  | 'time_budget_hit'
  | 'cell_budget'
  | 'resolution_limited';
export type LocalizationPickStatus =
  | 'accepted'
  | 'rejected_no_trigger'
  | 'rejected_no_refinement'
  | 'rejected_low_snr'
  | 'rejected_inconsistent'
  | 'rejected_saturated'
  | 'rejected_ambiguous';
export type LocalizationPartialErrorCode =
  | 'run_record_parse_failed'
  | 'run_record_read_failed'
  | 'picks_record_parse_failed'
  | 'picks_listing_failed'
  | 'listing_enumeration_failed';

const LOCALIZATION_RUN_TERMINAL_STATUSES: readonly LocalizationRunTerminalStatus[] = [
  'none', 'iteration_limit', 'time_budget_skipped', 'time_budget_hit', 'cell_budget', 'resolution_limited',
];
const LOCALIZATION_PICK_STATUSES: readonly LocalizationPickStatus[] = [
  'accepted', 'rejected_no_trigger', 'rejected_no_refinement', 'rejected_low_snr', 'rejected_inconsistent',
  'rejected_saturated', 'rejected_ambiguous',
];
const LOCALIZATION_PARTIAL_ERROR_CODES: readonly LocalizationPartialErrorCode[] = [
  'run_record_parse_failed', 'run_record_read_failed', 'picks_record_parse_failed', 'picks_listing_failed',
  'listing_enumeration_failed',
];

function isOneOf<T extends readonly string[]>(value: unknown, values: T): value is T[number] {
  return typeof value === 'string' && values.includes(value);
}

function decodeSessionEpoch(value: Record<string, unknown>, entity: string): {
  session_epoch_known: boolean;
  session_epoch_timestamp_us: number | null;
} {
  const knownValue = value.session_epoch_known;
  const timestampValue = value.session_epoch_timestamp_us;
  const known = knownValue === undefined ? false : knownValue;
  const timestamp = timestampValue === undefined ? null : timestampValue;
  if (typeof known !== 'boolean') throw new Error(`Invalid ${entity} field: session_epoch_known.`);
  if (timestamp !== null && (typeof timestamp !== 'number' || !Number.isSafeInteger(timestamp))) {
    throw new Error(`Invalid ${entity} field: session_epoch_timestamp_us.`);
  }
  if ((known && typeof timestamp !== 'number') || (!known && timestamp !== null)) {
    throw new Error(`Invalid ${entity} field: session_epoch_timestamp_us.`);
  }
  return { session_epoch_known: known, session_epoch_timestamp_us: timestamp };
}

export interface LocalizationVelocityRange {
  v_min_mps: number;
  v_max_mps: number;
  /** 0/0 = no Vp/Vs bound. */
  vp_vs_min: number;
  vp_vs_max: number;
  source: LocalizationVelocityRangeSource;
}

/**
 * MAX-301 decision C: a run whose method found the arrivals inconsistent with
 * the velocity range is never the primary result. It stays listed with a
 * warning. Every place that picks "the" result must use this predicate.
 */
export { primaryCandidate as runIsPrimaryCandidate } from '../domain/currentLocalization';

export interface LocalizationRun {
  schema_version: number;
  object_id: string;
  session_id: string;
  computed_at_ms: number;
  kind: 'individual_method' | 'joint_fusion';
  method_name: string;
  method_version: number;
  channel_mask_used: number;
  channel_mask_rejected: number;
  dimensionality: 'insufficient' | 'planar_2d' | 'capable_3d';
  geometry_computed_at_ms: number;
  propagation_model_name: string;
  material?: string;
  propagation_speed_mps: number;
  propagation_speed_uncertainty_mps: number;
  confidence_score: number;
  /** MAX-212: redundancy of a pick-based fit; 0 = exactly determined (unverified), -1/absent = n/a. */
  degrees_of_freedom?: number;
  /** Methods that estimate the event's own velocities (TDCAS, PSAFUVS, SUEA, PSP; eikonal and Bayesian when the speed is uncertain): P (or single-phase) and S; absent = not estimated. */
  estimated_p_velocity_mps?: number;
  estimated_s_velocity_mps?: number;
  /** MAX-301 (schema v5): the velocity range the run used; absent in v3/v4 records. */
  velocity_range?: LocalizationVelocityRange;
  /** MAX-301 (schema v5): TDCAS/PSAFUVS/SUEA verdict on that range; absent = unknown. */
  velocity_status?: LocalizationVelocityStatus;
  /** MAX-414 (schema v6): whether this run actually applied the current scan constraint. */
  scan_constraint_applied?: boolean | null;
  /** MAX-414 (schema v6): CRC identity of the scan used by a constrained run. */
  scan_frame_id?: string | null;
  /** MAX-414 (schema v6): occupancy generation consumed by the run. */
  occupancy_created_at_ms?: number | null;
  /** MAX-414 (schema v6): registration geometry generation consumed by the run. */
  registration_geometry_computed_at_ms?: number | null;
  /** Bayesian methods: the posterior's spread and credible region; absent = not computed. */
  uncertainty?: LocalizationRunUncertainty;
  solved: boolean;
  /** MAX-132 wave B (schema v7); older records decode as `none`. */
  terminal_status: LocalizationRunTerminalStatus;
  /** Absolute timestamp for recording sample zero; null means unknown. */
  session_epoch_known: boolean;
  session_epoch_timestamp_us: number | null;
  uncertainty_too_high?: boolean;
  /** Issue #50; absent = no search volume (older sessions). */
  search?: LocalizationRunSearch;
  source_position?: LocalizationRunPosition;
  emission_time_us?: number;
  rms_residual_us?: number;
  iterations?: number;
  converged?: boolean;
  rejection_reason?: string;
}

const LOCALIZATION_SEARCH_VOLUMES = ['none', 'scan_envelope', 'sensors'] as const;
const LOCALIZATION_DETERMINABILITIES = ['not_applicable', 'determined', 'not_computed_planar', 'not_determinable'] as const;

function validLocalizationSearch(value: unknown): boolean {
  if (!isRecord(value) || Array.isArray(value)) return false;
  const extent = (field: unknown): boolean => typeof field === 'number' && Number.isFinite(field) && field >= 0;
  if (value.sensor_axis_mm !== undefined || value.within_2m3 !== undefined) {
    if ((value.sensor_axis_mm !== 150 && value.sensor_axis_mm !== 500) || typeof value.within_2m3 !== 'boolean') return false;
    if (value.within_2m3 && (value.volume === 'none' || value.depth !== 'determined' || value.range !== 'determined' ||
      value.at_boundary || value.ambiguous)) return false;
  }
  return isOneOf(value.volume, LOCALIZATION_SEARCH_VOLUMES)
    && isOneOf(value.depth, LOCALIZATION_DETERMINABILITIES) && isOneOf(value.range, LOCALIZATION_DETERMINABILITIES)
    && extent(value.horizontal_m) && extent(value.below_m)
    && ['far_pass', 'from_far_pass', 'ambiguous', 'at_boundary'].every((key) => typeof value[key] === 'boolean')
    && (value.far_status === undefined || isOneOf(value.far_status, LOCALIZATION_FAR_STATUSES));
}

/** Decodes additive MAX-414 and MAX-132 fields while leaving legacy records valid. */
export function decodeLocalizationRun(value: unknown): LocalizationRun {
  if (!isRecord(value) || Array.isArray(value)) throw new Error('Invalid localization run record.');
  const decoded = { ...value };
  const nullableBoolean = (key: string): void => {
    const field = value[key];
    if (!Object.prototype.hasOwnProperty.call(value, key) || field === undefined) return;
    if (field !== null && typeof field !== 'boolean') throw new Error(`Invalid localization run field: ${key}.`);
  };
  const nullableString = (key: string): void => {
    const field = value[key];
    if (!Object.prototype.hasOwnProperty.call(value, key) || field === undefined) return;
    if (field !== null && typeof field !== 'string') throw new Error(`Invalid localization run field: ${key}.`);
  };
  const nullableTimestamp = (key: string): void => {
    const field = value[key];
    if (!Object.prototype.hasOwnProperty.call(value, key) || field === undefined) return;
    if (field !== null && (typeof field !== 'number' || !Number.isFinite(field) || field < 0)) {
      throw new Error(`Invalid localization run field: ${key}.`);
    }
  };
  nullableBoolean('scan_constraint_applied');
  nullableString('scan_frame_id');
  nullableTimestamp('occupancy_created_at_ms');
  nullableTimestamp('registration_geometry_computed_at_ms');
  if (value.rejection_reason !== undefined && typeof value.rejection_reason !== 'string') {
    throw new Error('Invalid localization run field: rejection_reason.');
  }
  if (value.search !== undefined && !validLocalizationSearch(value.search)) {
    throw new Error('Invalid localization run field: search.');
  }
  if (isRecord(value.search) && value.search.sensor_axis_mm !== undefined &&
    (!value.solved || value.kind !== 'joint_fusion' || (value.search.within_2m3 &&
      (value.dimensionality !== 'capable_3d' || value.channel_mask_used !== 15)))) {
    throw new Error('Invalid localization target.');
  }
  const terminalStatus = value.terminal_status === undefined ? 'none' : value.terminal_status;
  if (!isOneOf(terminalStatus, LOCALIZATION_RUN_TERMINAL_STATUSES)) {
    throw new Error('Invalid localization run field: terminal_status.');
  }
  return {
    ...decoded,
    terminal_status: terminalStatus,
    ...decodeSessionEpoch(value, 'localization run'),
  } as unknown as LocalizationRun;
}

function decodeLocalizationPickPhase(value: unknown): LocalizationPickPhase {
  if (!isRecord(value) || Array.isArray(value)) throw new Error('Invalid localization S-pick record.');
  const decoded: LocalizationPickPhase = {};
  if (value.status !== undefined) {
    if (!isOneOf(value.status, LOCALIZATION_PICK_STATUSES)) throw new Error('Invalid localization S-pick field: status.');
    decoded.status = value.status;
  }
  if (value.reason !== undefined) {
    if (typeof value.reason !== 'string') throw new Error('Invalid localization S-pick field: reason.');
    decoded.reason = value.reason;
  }
  if (value.method !== undefined) {
    if (value.method !== 'sta_lta_refined') throw new Error('Invalid localization S-pick field: method.');
    decoded.method = value.method;
  }
  for (const field of ['sample_index', 'arrival_time_us', 'snr', 'uncertainty_us'] as const) {
    const number = value[field];
    if (number !== undefined) {
      const minimum = field === 'sample_index' || field === 'uncertainty_us' ? 0 : Number.NEGATIVE_INFINITY;
      const validInteger = field !== 'sample_index' || Number.isSafeInteger(number);
      if (typeof number !== 'number' || !Number.isFinite(number) || number < minimum || !validInteger) {
        throw new Error(`Invalid localization S-pick field: ${field}.`);
      }
      decoded[field] = number;
    }
  }
  if (value.subsample_offset !== undefined) {
    const offset = value.subsample_offset;
    if (typeof offset !== 'number' || !Number.isFinite(offset) || offset <= -1 || offset > 0) {
      throw new Error('Invalid localization S-pick field: subsample_offset.');
    }
    decoded.subsample_offset = offset;
  }
  return decoded;
}

function decodeLocalizationPickChannel(value: unknown): LocalizationPickChannel {
  if (!isRecord(value) || Array.isArray(value)) throw new Error('Invalid localization pick channel.');
  if (!Number.isSafeInteger(value.channel) || typeof value.channel !== 'number' || value.channel < 1) {
    throw new Error('Invalid localization pick channel field: channel.');
  }
  if (typeof value.participating !== 'boolean') throw new Error('Invalid localization pick channel field: participating.');
  if (!isOneOf(value.status, LOCALIZATION_PICK_STATUSES)) throw new Error('Invalid localization pick channel field: status.');
  if (typeof value.method !== 'string') throw new Error('Invalid localization pick channel field: method.');
  if (value.reason !== undefined && typeof value.reason !== 'string') {
    throw new Error('Invalid localization pick channel field: reason.');
  }
  for (const field of ['arrival_sample_index', 'arrival_time_s', 'snr', 'uncertainty_samples'] as const) {
    const number = value[field];
    if (typeof number !== 'number' || !Number.isFinite(number) || number < 0) {
      throw new Error(`Invalid localization pick channel field: ${field}.`);
    }
  }
  if (value.arrival_subsample_offset !== undefined &&
    (typeof value.arrival_subsample_offset !== 'number' || !Number.isFinite(value.arrival_subsample_offset))) {
    throw new Error('Invalid localization pick channel field: arrival_subsample_offset.');
  }
  let s_pick: LocalizationPickPhase | undefined;
  if (value.s_pick !== undefined) s_pick = decodeLocalizationPickPhase(value.s_pick);
  return {
    channel: value.channel,
    participating: value.participating,
    status: value.status,
    method: value.method,
    arrival_sample_index: value.arrival_sample_index as number,
    arrival_subsample_offset: value.arrival_subsample_offset as number | undefined,
    arrival_time_s: value.arrival_time_s as number,
    snr: value.snr as number,
    uncertainty_samples: value.uncertainty_samples as number,
    reason: value.reason as string | undefined,
    ...(s_pick === undefined ? {} : { s_pick }),
  };
}

function decodeLocalizationPickRecord(value: unknown): LocalizationPickRecord {
  if (!isRecord(value) || Array.isArray(value) || !Array.isArray(value.channels)) {
    throw new Error('Invalid localization pick record.');
  }
  return {
    ...value,
    channels: value.channels.map(decodeLocalizationPickChannel),
    ...decodeSessionEpoch(value, 'localization pick record'),
  } as unknown as LocalizationPickRecord;
}

export function decodeLocalizationRunListing(value: unknown): LocalizationRunListing {
  if (!isRecord(value) || Array.isArray(value)) {
    throw new Error('Invalid localization run listing.');
  }
  /* Older firmware and minimal responses may omit either list: absent means empty, a present non-array is malformed. */
  const runs: unknown = value.runs === undefined ? [] : value.runs;
  const picks: unknown = value.picks === undefined ? [] : value.picks;
  if (!Array.isArray(runs) || !Array.isArray(picks)) {
    throw new Error('Invalid localization run listing.');
  }
  for (const field of ['pb2_archive_available', 'pb2_archive_required']) {
    if (value[field] !== undefined && typeof value[field] !== 'boolean') {
      throw new Error('Invalid localization listing field: ' + field);
    }
  }
  const partialError = value.partial_error === undefined ? false : value.partial_error;
  if (typeof partialError !== 'boolean') throw new Error('Invalid localization listing field: partial_error.');
  const rawPartialErrors = value.partial_errors === undefined ? [] : value.partial_errors;
  if (!Array.isArray(rawPartialErrors) || rawPartialErrors.some((code) => !isOneOf(code, LOCALIZATION_PARTIAL_ERROR_CODES))) {
    throw new Error('Invalid localization listing field: partial_errors.');
  }
  return {
    ...value,
    partial_error: partialError,
    partial_errors: rawPartialErrors,
    runs: runs.map(decodeLocalizationRun),
    picks: picks.map(decodeLocalizationPickRecord),
  } as unknown as LocalizationRunListing;
}

export interface LocalizationSessionPodGeometry {
  pod: number;
  computed: boolean;
  leveled: boolean;
  assigned?: boolean;
  node_id?: number | null;
  hardware_id?: string | null;
  position_source?: 'none' | 'channel_sounding' | 'channel_sounding_baro' | 'apriltag_center_approx' | 'apriltag_layout';
  /** The AprilTag whose centre gave the position (apriltag_center_approx only). */
  tag_id?: number;
  x_mm?: number;
  y_mm?: number;
  z_mm?: number;
  /** Largest |solved - measured| CS distance for this pod (MAX-205). */
  residual_mm?: number;
  /** MAX-144: 1-sigma position uncertainty (mm); 0 = n/a, 2147483647 = undetermined. */
  uncertainty_mm?: number;
  computed_at_ms?: number;
  source_sample_uptime_ms?: number;
  esp_receipt_uptime_ms?: number;
  source_age_ms_at_start?: number | null;
  height_reference_generation?: number;
}

export interface LocalizationGeometryProvenance {
  solver?: string;
  solver_version?: string;
  refined?: boolean;
  refine_iterations?: number;
  topology_generation?: number;
  cs_membership_generation?: number;
  main_height_reference_generation?: number;
  setup_id?: string;
  start_uptime_ms?: number;
  /** The topology the geometry was made on; absent for a session recorded before it was kept (the MAIN-origin kind). */
  topology_mode?: 'main_present' | 'remote_only';
  /** The node at the origin of a REMOTE_ONLY layout (the lowest REMOTE); never node 0. */
  anchor_node_id?: number;
}

export interface LocalizationSessionGeometry {
  available: boolean;
  z_policy_effective?: 'planar' | 'barometric_relative';
  z_fallback_reason?: string;
  provenance?: LocalizationGeometryProvenance;
  pods: LocalizationSessionPodGeometry[];
}

export interface LocalizationCsPair {
  node_a: number;
  node_b: number;
  valid: boolean;
  distance_mm: number;
  confidence: number;
  attempts: number;
  valid_samples: number;
  /** MAX-206: robust spread of the accepted samples (mm) and outliers dropped. */
  spread_mm?: number;
  rejected_samples?: number;
  state?: string;
  last_failure?: string;
  provider_quality_flags?: number;
  scheduler_quality_flags?: number;
}

export interface LocalizationSessionCsPairs {
  available: boolean;
  pairs: LocalizationCsPair[];
}

export interface LocalizationPickChannel {
  channel: number;
  participating: boolean;
  status: LocalizationPickStatus;
  method: string;
  arrival_sample_index: number;
  arrival_subsample_offset?: number;
  arrival_time_s: number;
  snr: number;
  uncertainty_samples: number;
  reason?: string;
  s_pick?: LocalizationPickPhase;
}

export interface LocalizationPickPhase {
  status?: LocalizationPickStatus;
  reason?: string;
  method?: 'sta_lta_refined';
  sample_index?: number;
  subsample_offset?: number;
  arrival_time_us?: number;
  snr?: number;
  uncertainty_us?: number;
}

export interface LocalizationPickRecord {
  schema_version: number;
  object_id: string;
  session_id: string;
  computed_at_ms: number;
  session_epoch_known: boolean;
  session_epoch_timestamp_us: number | null;
  channels: LocalizationPickChannel[];
}

/** What was doubtful when the recording started; shown to the operator, never blocking (absent in older sessions). */
export interface LocalizationSessionDiagnostic {
  available: boolean;
  gate_bypassed?: boolean;
  partial_geometry?: boolean;
  /** Node pairs the confirmed geometry left out, as "a-b". */
  excluded_pairs?: string[];
  source_suspicious?: boolean;
  source_unhealthy?: boolean;
  /** The AD7606 looked suspicious or stale when the recording ended. */
  source_fault_at_stop?: boolean;
}

export interface LocalizationRunListing {
  pb2_archive_available?: boolean;
  pb2_archive_required?: boolean;
  esp32_analysis_max_rate_hz?: number;
  object_id: string;
  session_id: string;
  geometry: LocalizationSessionGeometry;
  cs_pairs: LocalizationSessionCsPairs;
  diagnostic?: LocalizationSessionDiagnostic;
  partial_error: boolean;
  partial_errors: LocalizationPartialErrorCode[];
  picks: LocalizationPickRecord[];
  runs: LocalizationRun[];
}

export function fetchLocalizationRuns(
  objectId: string,
  sessionId: string,
  options: ApiRequestOptions = {},
): Promise<LocalizationRunListing> {
  const query = new URLSearchParams({ object_id: objectId, session_id: sessionId });
  return jsonRequest<unknown>(
    `/api/localization/runs?${query.toString()}`,
    {},
    DEVICE_API_EXTENDED_TIMEOUT_MS,
    'normal',
    options,
  ).then(decodeLocalizationRunListing);
}

export const SESSION_SEARCH_VOLUME_REASONS = [
  'not_saved', 'recording_active', 'not_recorded', 'unreadable', 'geometry_unavailable', 'unavailable',
] as const;
export type SessionSearchVolumeReason = (typeof SESSION_SEARCH_VOLUME_REASONS)[number];

/**
 * Issue #50: the volume the device's calculation of a recording searches beyond the near bounds, as the calculation itself builds it, or why it
 * searches near the sensors only. The box is in the scan frame for 'scan_envelope' and in the sensor frame for 'sensors'; its top is at the highest
 * sensor, and a planar (three-sensor) search is a flat layer. The added space is unobserved, never measured material.
 */
export type SessionSearchVolume =
  | { available: false; reason: SessionSearchVolumeReason }
  | {
    available: true;
    reference: 'scan_envelope' | 'sensors';
    horizontalM: number;
    belowM: number;
    planar: boolean;
    occupancyVersionMismatch?: true;
    boxMin: [number, number, number];
    boxMax: [number, number, number];
    /** Row-major rigid transform sensor frame -> the box's frame. */
    sensorToFrame: number[];
  };

export function decodeSessionSearchVolume(value: unknown, objectId: string, sessionId: string): SessionSearchVolume {
  const invalid = (): never => { throw new Error('Invalid search volume response.'); };
  if (!isRecord(value) || value.object_id !== objectId || value.session_id !== sessionId) return invalid();
  if (value.available === false) {
    return isOneOf(value.reason, SESSION_SEARCH_VOLUME_REASONS) ? { available: false, reason: value.reason } : invalid();
  }
  const numbers = (field: unknown, length: number): number[] => (
    Array.isArray(field) && field.length === length && field.every((entry) => typeof entry === 'number' && Number.isFinite(entry))
      ? field as number[] : invalid());
  const boxMin = numbers(value.box_min, 3);
  const boxMax = numbers(value.box_max, 3);
  const positive = (field: unknown): number => (typeof field === 'number' && Number.isFinite(field) && field > 0 ? field : invalid());
  if (value.available !== true || (value.reference !== 'scan_envelope' && value.reference !== 'sensors') || typeof value.planar !== 'boolean' ||
      boxMin.some((low, axis) => low > boxMax[axis])) return invalid();
  return {
    available: true,
    reference: value.reference,
    horizontalM: positive(value.horizontal_m),
    belowM: positive(value.below_m),
    planar: value.planar,
    ...(value.occupancy_version_mismatch === true ? { occupancyVersionMismatch: true as const } : {}),
    boxMin: [boxMin[0], boxMin[1], boxMin[2]],
    boxMax: [boxMax[0], boxMax[1], boxMax[2]],
    sensorToFrame: numbers(value.sensor_to_frame, 16),
  };
}

export function fetchSessionSearchVolume(objectId: string, sessionId: string, options: ApiRequestOptions = {}): Promise<SessionSearchVolume> {
  const query = new URLSearchParams({ object_id: objectId, session_id: sessionId, search_volume: '1' });
  return jsonRequest<unknown>(`/api/localization/runs?${query.toString()}`, {}, DEVICE_API_EXTENDED_TIMEOUT_MS, 'normal', options)
    .then((value) => decodeSessionSearchVolume(value, objectId, sessionId));
}

/** What the phone needs to calculate a finished session itself: the numbers and the frozen geometry. */
export interface SessionExportMeta {
  objectId: string;
  sessionId: string;
  sampleRateHz: number;
  frames: number;
  formatVersion: number;
  geometrySource: 'channel_sounding' | 'apriltag';
  /** The object the calculation reads: {"geometry": {"pods": [...]}}. */
  geometry: unknown;
}

export function fetchSessionExportMeta(objectId: string, sessionId: string, options: ApiRequestOptions = {}): Promise<SessionExportMeta> {
  const query = new URLSearchParams({ object_id: objectId, session_id: sessionId, export: 'meta' });
  return jsonRequest<Record<string, unknown>>(
    `/api/localization/runs?${query.toString()}`, {}, DEVICE_API_EXTENDED_TIMEOUT_MS, 'normal', options,
  ).then((body) => {
    const source = body.geometry_source;
    if (body.ok !== true || typeof body.sample_rate_hz !== 'number' || typeof body.frames !== 'number' ||
        typeof body.format_version !== 'number' || (source !== 'channel_sounding' && source !== 'apriltag') ||
        typeof body.geometry !== 'object' || body.geometry === null) {
      throw new Error('ESP session export: the answer is not what was asked for');
    }
    return {
      objectId, sessionId, sampleRateHz: body.sample_rate_hz, frames: body.frames, formatVersion: body.format_version,
      geometrySource: source, geometry: body.geometry,
    };
  });
}

export const DEVICE_API_SAMPLES_TIMEOUT_MS = 120000;

/** samples.bin of a finished session, exactly as it lies on the card. A short body is an error, never a shorter recording. */
export function downloadSessionSamples(
  objectId: string,
  sessionId: string,
  onProgress?: (receivedBytes: number, totalBytes: number) => void,
): Promise<ArrayBuffer> {
  const query = new URLSearchParams({ object_id: objectId, session_id: sessionId, export: 'samples' });
  return queuedApiRequest(async (context) => {
    const checkDownload = () => {
      if (context.timedOut) throw new Error(`ESP samples download timeout (${DEVICE_API_SAMPLES_TIMEOUT_MS} ms)`);
      if (context.preempted) throw new BulkTransferPreemptedError();
    };
    const timeout = globalThis.setTimeout(() => {
      context.timedOut = true;
      context.controller.abort();
    }, DEVICE_API_SAMPLES_TIMEOUT_MS);
    try {
      let response: Response;
      try {
        response = await fetch(`/api/localization/runs?${query.toString()}`, {
          cache: 'no-store', credentials: 'same-origin', signal: context.controller.signal,
          headers: { Accept: 'application/octet-stream' },
        });
      } catch (reason) {
        throw new Error(`ESP samples download network error: ${errorText(reason)}`);
      }
      checkDownload();
      if (!response.ok) throw new Error(`ESP samples download ${response.status}`);
      const announced = Number(response.headers.get('X-Samples-Bytes'));
      if (!Number.isInteger(announced) || announced <= 0) throw new Error('ESP samples download: no announced length');
      const chunks: Uint8Array[] = [];
      let received = 0;
      const reader = response.body?.getReader();
      if (reader === undefined) {
        const whole = new Uint8Array(await response.arrayBuffer());
        checkDownload();
        chunks.push(whole);
        received = whole.length;
      } else {
        for (;;) {
          const { done, value } = await reader.read();
          checkDownload();
          if (done) break;
          chunks.push(value);
          received += value.length;
          onProgress?.(received, announced);
        }
      }
      if (received !== announced) throw new Error(`ESP samples download is incomplete (${received} of ${announced} bytes)`);
      const bytes = new Uint8Array(received);
      let at = 0;
      for (const chunk of chunks) { bytes.set(chunk, at); at += chunk.length; }
      return bytes.buffer;
    } catch (reason) {
      checkDownload();
      throw reason;
    } finally {
      globalThis.clearTimeout(timeout);
    }
  }, 'bulk');
}

export interface PhoneCalculationUpload {
  objectId: string;
  sessionId: string;
  picks: unknown | null;
  runs: unknown[];
}

/** The records the phone calculated, in the schema the device stores; the device checks them before it writes anything. */
export function uploadPhoneCalculation(result: PhoneCalculationUpload): Promise<{ ok: boolean; runs: number; picks: boolean }> {
  return jsonRequest<{ ok: boolean; runs: number; picks: boolean }>('/api/localization/runs', {
    method: 'POST',
    body: JSON.stringify({ object_id: result.objectId, session_id: result.sessionId, picks: result.picks, runs: result.runs }),
  }, DEVICE_API_EXTENDED_TIMEOUT_MS, 'bulk').then((response) => {
    if (response.ok) notifyLocalizationChanged(result.objectId, result.sessionId);
    return response;
  });
}

/** The background "Calculate source" job: progress, measured timings and stack. */
export function fetchLocalizationJob(options: ApiRequestOptions = {}): Promise<LocalizationJobStatus> {
  return jsonRequest<LocalizationJobStatus>('/api/localization/runs?job=status', {}, DEVICE_API_CONTROL_TIMEOUT_MS, 'normal', options);
}

export function capturePhoneLocation(): Promise<PhoneLocationInput> {
  if (!('geolocation' in navigator)) {
    return Promise.reject(new Error('Geolocation is not supported by this browser.'));
  }

  return new Promise((resolve, reject) => {
    navigator.geolocation.getCurrentPosition(
      (position) => resolve({
        latitude: position.coords.latitude,
        longitude: position.coords.longitude,
        accuracy_m: position.coords.accuracy,
        altitude_m: position.coords.altitude,
        altitude_accuracy_m: position.coords.altitudeAccuracy,
        captured_at_ms: Math.floor(position.timestamp),
      }),
      (error) => reject(new Error(`Phone GPS unavailable: ${error.message}`)),
      {
        enableHighAccuracy: true,
        maximumAge: 0,
        timeout: 15000,
      },
    );
  });
}
