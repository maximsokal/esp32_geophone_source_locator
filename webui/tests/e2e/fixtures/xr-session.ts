import type { Page } from '@playwright/test';
import { FakeXrLayer, FakeXrSession } from '../../xr/support/xrFakes';

/** Simulates the device XR protocol only; the production runtime, Workers and WebGL still run. */
export async function installJourneyXr(page: Page, blendMode: 'opaque' | 'alpha-blend' | 'additive' = 'opaque', gestureOnly = false, failure?: 'camera' | 'webxr',
  tags?: readonly { position: readonly [number, number, number]; size: number }[],
  depthAt?: (u: number, v: number) => number) {
  await page.addInitScript({ content: `(() => {
    const FakeXrSession = ${FakeXrSession.toString()};
    const FakeXrLayer = ${FakeXrLayer.toString()};
    let session = null;
    let requests = 0;
    let dy = 0;
    let drift = 0;
    let roll = 0;
    let pitch = 0;
    let depthMeters = 1.5;
    let tracking = 'tracked';
    const reference = Object.assign(new EventTarget(), {
      getOffsetReferenceSpace: transform => ({ offset: transform.position }),
    });
    let depthReads = 0;
    let depthSubmissions = 0;
    let holdDetector = false;
    let tagsVisible = true;
    let xBias = 0;
    let tagTamper = null;
    let tamperedPosted = 0;
    let tamperedDelivered = 0;
    let heldDetectorResult = null;
    const tags = ${JSON.stringify(tags ?? null)};
    const taggedViews = new Map();
    const cameraBinding = tags === null ? undefined : class {
      constructor(_session, gl) {
        this.texture = gl.createTexture();
        const previous = gl.getParameter(gl.TEXTURE_BINDING_2D);
        gl.bindTexture(gl.TEXTURE_2D, this.texture);
        gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, 1, 1, 0, gl.RGBA, gl.UNSIGNED_BYTE, new Uint8Array([127,127,127,255]));
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.NEAREST);
        gl.bindTexture(gl.TEXTURE_2D, previous);
      }
      getCameraImage() { return this.texture; }
    };
    if (tags !== null) {
      // Supply projected optical detections at the detector boundary. Capture,
      // pose estimation, depth fusion, and the rest of the app are production.
      const postMessage = Worker.prototype.postMessage;
      Worker.prototype.postMessage = function (message, transfers) {
        if (message.type === 'frame' && message.context) depthSubmissions++;
        if (message.type !== 'detect') return postMessage.call(this, message, transfers);
        const view = taggedViews.get(message.capturedAtMs);
        if (view === undefined) throw new Error('No XR view for the captured tag image');
        const m = view.matrix;
        const detections = tags.map((tag, tagId) => ({ ...tag, tagId })).filter(({ tagId }) => tagsVisible === true || (Array.isArray(tagsVisible) && tagsVisible.includes(tagId))).map(({position: [x,y,z], size, tagId}) => ({
          tagId, hammingDistance: 0,
          corners: [[-1,-1],[1,-1],[1,1],[-1,1]].map(([dx,dy]) => {
            const tamperIndex = tagTamper === null ? -1 : tagTamper.ids.indexOf(tagId);
            const shift = tamperIndex < 0 ? [0,0,0] : Array.isArray(tagTamper.by[0]) ? tagTamper.by[tamperIndex] : tagTamper.by;
            const wx = x + shift[0] + (dx * size) / 2 - view.position.x;
            const wy = y + shift[1] + (dy * size) / 2 - (view.position.y - view.drift);
            const wz = z + shift[2] - view.position.z;
            const vx = m[0] * wx + m[1] * wy + m[2] * wz;
            const vy = m[4] * wx + m[5] * wy + m[6] * wz;
            const vz = m[8] * wx + m[9] * wy + m[10] * wz;
            const depth = Math.max(1e-4, -vz);
            return [(1 + vx / depth) / 2, (1 - vy / depth) / 2];
          }),
        }));
        const tampered = tagTamper !== null;
        if (tampered) tamperedPosted++;
        const deliver = () => {
          this.dispatchEvent(new MessageEvent('message', { data: {
            type: 'result', requestId: message.requestId, epoch: message.epoch, detections, pass: 'full',
          } }));
          if (tampered) tamperedDelivered++;
        };
        if (holdDetector) heldDetectorResult = deliver;
        else queueMicrotask(deliver);
      };
    }
    const hasGesture = () => window.event?.type === 'click' && window.event?.isTrusted === true;
    if (${gestureOnly}) {
      Object.defineProperty(navigator, 'userActivation', { configurable: true, value: { get isActive() { return hasGesture(); } } });
    }
    Object.defineProperty(navigator, 'xr', { configurable: true, value: {
      isSessionSupported: async () => ${failure !== 'webxr'},
      requestSession: async () => {
        requests++;
        if (${gestureOnly} && !hasGesture()) throw new DOMException('Transient activation has expired', 'NotAllowedError');
        if (${failure === 'camera'}) throw new DOMException('Camera permission denied', 'NotAllowedError');
        session = new FakeXrSession();
        session.referenceSpacePromises.set('local-floor',Promise.resolve(reference));
        Object.assign(session, { environmentBlendMode: ${JSON.stringify(blendMode)}, depthUsage: 'cpu-optimized', depthDataFormat: 'luminance-alpha', depthType: 'raw', depthActive: true });
        return session;
      }
    }});
    Object.assign(window, { XRWebGLLayer: FakeXrLayer, XRWebGLBinding: cameraBinding,
      XRRigidTransform: class { constructor(position,orientation) { this.position=position; this.orientation=orientation; } },
      __journeyXr: {
        state: () => ({ requests, active: session?.active === true }),
        end: () => session?.end(),
        hasCapture: () => (session?.rafRequests ?? 0) > 0,
        holdDetector: () => { holdDetector = true; },
        detectorIsHeld: () => heldDetectorResult !== null,
        releaseDetector: () => {
          holdDetector = false;
          heldDetectorResult?.();
          heldDetectorResult = null;
        },
        depthCounters: () => ({ depthReads, depthSubmissions }),
        setTrackingOffset: (meters) => { dy = meters; },
        /* The reported pose jumps by this much while the camera image does not: a tracking drift, as ARCore produces. */
        setPoseDrift: (meters) => { drift = meters; },
        setRollRadians: (rad) => { roll = rad; },
        setPitchRadians: (rad) => { pitch = rad; },
        setDepthMeters: (m) => { depthMeters = m; },
        setTracking: (state) => { tracking = state; },
        setCameraBias: (meters) => { xBias = meters; },
        setTagsVisible: (visible) => { tagsVisible = visible; },
        setTagTamper: (ids, by) => { tagTamper = ids === null ? null : { ids, by }; if (ids !== null) { tamperedPosted = 0; tamperedDelivered = 0; } },
        /** Detector results that were built while a tamper was active: requested of the detector, and handed to the app. */
        tamperedDetections: () => ({ posted: tamperedPosted, delivered: tamperedDelivered }),
        resetReference: () => reference.dispatchEvent(new Event('reset')),
        frame: (index) => {
          if (tags !== null && session?.active !== true) return;
          const x = (tags === null ? index * 0.025 : (20 - Math.abs(index % 40 - 20)) * 0.025) + xBias;
          const cr = Math.cos(roll), sr = Math.sin(roll);
          const cp = Math.cos(pitch), sp = Math.sin(pitch);
          // Column-major R = Rx(pitch) * Rz(roll)
          const matrix = new Float32Array([
            cr, cp * sr, sp * sr, 0,
            -sr, cp * cr, sp * cr, 0,
            0, -sp, cp, 0,
            x, dy + drift, 0, 1,
          ]);
          const position = { x, y: dy + drift, z: 0 };
          const hp = pitch / 2, hr = roll / 2;
          const orientation = {
            x: Math.sin(hp) * Math.cos(hr),
            y: -Math.sin(hp) * Math.sin(hr),
            z: Math.cos(hp) * Math.sin(hr),
            w: Math.cos(hp) * Math.cos(hr),
          };
          const projectionMatrix = new Float32Array([1,0,0,0,0,1,0,0,0,0,-1.002,-1,0,0,-0.2002,0]);
          const transform = { matrix, position, orientation };
          const view = { projectionMatrix, transform, camera: tags === null ? undefined : { width: 1024, height: 1024 } };
          const time = 1000 + index * 250;
          taggedViews.set(time, { position, matrix, drift });
          session.driveNextFrame(time, {
            session, getViewerPose: (space) => {
              if(tracking === 'lost')return null;
              const emulatedPosition=tracking==='emulated';
              if(space?.offset===undefined)return {transform,views:[view],emulatedPosition};
              const p={x:x-space.offset.x,y:dy+drift-space.offset.y,z:-space.offset.z};
              const composed={...transform,position:p,matrix:Float32Array.from(matrix)};
              composed.matrix.set([p.x,p.y,p.z],12);
              return {transform:composed,views:[{...view,transform:composed}],emulatedPosition};
            },
            getDepthInformation: () => {
              depthReads++;
              return { width: 64, height: 48, getDepthInMeters: ${depthAt ? depthAt.toString() : '() => depthMeters'} };
            }
          });
        }
      }
    });
    for (const prototype of [WebGLRenderingContext.prototype, WebGL2RenderingContext.prototype]) {
      Object.defineProperty(prototype, 'makeXRCompatible', { configurable: true, value: async () => {} });
    }
  })();` });
}

type JourneyXr = { state: () => { requests: number; active: boolean }; frame: (index: number) => void };
export async function driveJourneyXr(page: Page) {
  for (let index = 0; index < 24; index++) {
    await page.evaluate(i => (window as unknown as { __journeyXr: JourneyXr }).__journeyXr.frame(i), index);
    // Let the real fusion Workers finish between the synthetic device frames.
    await page.waitForTimeout(50);
  }
}

export function journeyXrState(page: Page) {
  return page.evaluate(() => (window as unknown as { __journeyXr: JourneyXr }).__journeyXr.state());
}
