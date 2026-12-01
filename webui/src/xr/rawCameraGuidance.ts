import {
  lazyRgbDepthGuidanceFrame,
  type RgbDepthGuidanceFrame,
} from './rgbDepthGuidance';
import { NonBlockingRgbaReadback } from './webGlPixelReadback';
import type { TagCameraFrame } from './fiducial/tagDetectorClient';
import type { TagReadbackMode } from './xrCapabilityProfile';
import type { TagCaptureProfile } from './xrPerformanceProfiler';
import {
  captureWebGlRasterState,
  captureWebGlState,
  restoreWebGlRasterState,
  restoreWebGlState,
  setWebGlCopyRasterState,
  webGl2Context,
} from './webGlStateGuard';

export interface XrCameraLike {
  width: number;
  height: number;
}
export interface XrCameraViewLike {
  camera?: XrCameraLike | null;
  projectionMatrix?: ArrayLike<number>;
  transform?: { matrix: ArrayLike<number> };
}

export interface XrWebGlBindingLike {
  getCameraImage(camera: XrCameraLike): WebGLTexture | null;
}

export type XrWebGlBindingConstructorLike = new (
  session: object,
  context: WebGLRenderingContext | WebGL2RenderingContext,
) => XrWebGlBindingLike;

interface CameraReadbackMetadata {
  capturedAtMs: number;
  spatialEpoch?: number;
  projectionMatrix?: Float32Array;
  worldFromView?: Float32Array;
  cameraPosition?: readonly [number, number, number];
  cameraForward?: readonly [number, number, number];
}

export const RAW_CAMERA_GUIDANCE_WIDTH = 256;
export const RAW_CAMERA_GUIDANCE_HEIGHT = 144;

function compileShader(
  gl: WebGLRenderingContext | WebGL2RenderingContext,
  type: number,
  source: string,
): WebGLShader {
  const shader = gl.createShader(type);
  if (shader === null) throw new Error('Unable to allocate raw-camera guidance shader.');
  gl.shaderSource(shader, source);
  gl.compileShader(shader);
  if (!gl.getShaderParameter(shader, gl.COMPILE_STATUS)) {
    const message = gl.getShaderInfoLog(shader) ?? 'shader compilation failed';
    gl.deleteShader(shader);
    throw new Error(`Raw-camera guidance shader failed: ${message}`);
  }
  return shader;
}

function createProgram(gl: WebGLRenderingContext | WebGL2RenderingContext): WebGLProgram {
  // GLSL ES 1.00 is used because the runtime may fall back to WebGL1. Chromium
  // exposes the XR camera as a normal bottom-left-origin opaque WebGL texture.
  // We only sample it; ownership and lifetime remain with the user agent.
  const vertex = compileShader(gl, gl.VERTEX_SHADER, `
    attribute vec2 a_position;
    varying vec2 v_uv;
    void main() {
      v_uv = a_position * 0.5 + 0.5;
      gl_Position = vec4(a_position, 0.0, 1.0);
    }
  `);
  const fragment = compileShader(gl, gl.FRAGMENT_SHADER, `
    precision mediump float;
    uniform sampler2D u_camera;
    varying vec2 v_uv;
    void main() {
      gl_FragColor = texture2D(u_camera, v_uv);
    }
  `);
  const program = gl.createProgram();
  if (program === null) {
    gl.deleteShader(vertex);
    gl.deleteShader(fragment);
    throw new Error('Unable to allocate raw-camera guidance program.');
  }
  gl.attachShader(program, vertex);
  gl.attachShader(program, fragment);
  gl.linkProgram(program);
  gl.deleteShader(vertex);
  gl.deleteShader(fragment);
  if (!gl.getProgramParameter(program, gl.LINK_STATUS)) {
    const message = gl.getProgramInfoLog(program) ?? 'program link failed';
    gl.deleteProgram(program);
    throw new Error(`Raw-camera guidance program failed: ${message}`);
  }
  return program;
}

function captureMetadata(view: XrCameraViewLike, capturedAtMs: number, spatialEpoch?: number): CameraReadbackMetadata {
  if (
    view.projectionMatrix !== undefined && view.projectionMatrix.length >= 16 &&
    view.transform?.matrix !== undefined && view.transform.matrix.length >= 16
  ) {
    return {
      capturedAtMs,
      spatialEpoch,
      projectionMatrix: Float32Array.from(view.projectionMatrix),
      worldFromView: Float32Array.from(view.transform.matrix),
      cameraPosition: [Number(view.transform.matrix[12]), Number(view.transform.matrix[13]), Number(view.transform.matrix[14])],
      cameraForward: [-Number(view.transform.matrix[8]), -Number(view.transform.matrix[9]), -Number(view.transform.matrix[10])],
    };
  }
  return { capturedAtMs, spatialEpoch };
}

function buildGuidance(
  pixels: Uint8Array,
  metadata: CameraReadbackMetadata,
  width: number,
  height: number,
): RgbDepthGuidanceFrame {
  /* one copy out of the reused readback buffer; the maps are computed where they are read */
  return lazyRgbDepthGuidanceFrame(pixels.slice(), width, height, metadata.capturedAtMs, metadata);
}

/**
 * The frame handed to the AprilTag worker. `rgba` must be a buffer of its own (it is transferred); its rows stay as readPixels wrote them, bottom first,
 * and the worker turns them over.
 */
function buildTagFrame(
  rgba: Uint8Array,
  metadata: CameraReadbackMetadata,
  width: number,
  height: number,
): TagCameraFrame | null {
  if (metadata.projectionMatrix === undefined || metadata.worldFromView === undefined ||
      metadata.cameraPosition === undefined || metadata.cameraForward === undefined) return null;
  return {
    width, height, rgba, rowOrder: 'bottom-up', capturedAtMs: metadata.capturedAtMs,
    spatialEpoch: metadata.spatialEpoch,
    projectionMatrix: metadata.projectionMatrix, worldFromView: metadata.worldFromView,
    cameraPosition: metadata.cameraPosition, cameraForward: metadata.cameraForward,
    rgbaOwnership: 'owned',
  };
}

export class RawCameraGuidanceCapture {
  private readonly program: WebGLProgram;
  private readonly framebuffer: WebGLFramebuffer;
  private readonly targetTexture: WebGLTexture;
  private readonly vertexBuffer: WebGLBuffer;
  private readonly positionLocation: number;
  private readonly samplerLocation: WebGLUniformLocation;
  private readonly vertexArray: WebGLVertexArrayObject | null;
  private readonly asyncReadback: NonBlockingRgbaReadback<CameraReadbackMetadata> | null;
  private readonly width: number;
  private readonly height: number;
  private readonly pixels: Uint8Array;
  private disposed = false;

  constructor(
    private readonly gl: WebGLRenderingContext | WebGL2RenderingContext,
    width = RAW_CAMERA_GUIDANCE_WIDTH,
    height = RAW_CAMERA_GUIDANCE_HEIGHT,
    private readonly tagProfile?: TagCaptureProfile,
  ) {
    if (!Number.isInteger(width) || width <= 0 || !Number.isInteger(height) || height <= 0) {
      throw new Error('Raw-camera guidance dimensions must be positive integers.');
    }
    this.width = width;
    this.height = height;
    this.pixels = new Uint8Array(width * height * 4);
    const framebuffer = gl.createFramebuffer();
    const texture = gl.createTexture();
    const buffer = gl.createBuffer();
    if (framebuffer === null || texture === null || buffer === null) {
      if (framebuffer !== null) gl.deleteFramebuffer(framebuffer);
      if (texture !== null) gl.deleteTexture(texture);
      if (buffer !== null) gl.deleteBuffer(buffer);
      throw new Error('Unable to allocate raw-camera guidance GPU resources.');
    }

    const program = createProgram(gl);
    const positionLocation = gl.getAttribLocation(program, 'a_position');
    const samplerLocation = gl.getUniformLocation(program, 'u_camera');
    if (positionLocation < 0 || samplerLocation === null) {
      gl.deleteProgram(program);
      gl.deleteFramebuffer(framebuffer);
      gl.deleteTexture(texture);
      gl.deleteBuffer(buffer);
      throw new Error('Raw-camera guidance shader inputs are unavailable.');
    }

    const gl2 = webGl2Context(gl);
    const vertexArray = gl2?.createVertexArray() ?? null;
    // Falling back to mutating the caller's WebGL2 VAO would defeat the state
    // isolation guarantee. WebGL1 has no core VAO and is restored explicitly.
    if (gl2 !== null && vertexArray === null) {
      gl.deleteProgram(program);
      gl.deleteFramebuffer(framebuffer);
      gl.deleteTexture(texture);
      gl.deleteBuffer(buffer);
      throw new Error('Unable to allocate isolated raw-camera WebGL2 vertex array.');
    }

    this.program = program;
    this.framebuffer = framebuffer;
    this.targetTexture = texture;
    this.vertexBuffer = buffer;
    this.positionLocation = positionLocation;
    this.samplerLocation = samplerLocation;
    this.vertexArray = vertexArray;
    const previous = captureWebGlState(gl, positionLocation);

    try {
      gl.activeTexture(gl.TEXTURE0);
      gl.bindTexture(gl.TEXTURE_2D, texture);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
      gl.texImage2D(
        gl.TEXTURE_2D, 0, gl.RGBA, width, height, 0,
        gl.RGBA, gl.UNSIGNED_BYTE, null,
      );
      gl.bindFramebuffer(gl.FRAMEBUFFER, framebuffer);
      gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, texture, 0);
      if (gl.checkFramebufferStatus(gl.FRAMEBUFFER) !== gl.FRAMEBUFFER_COMPLETE) {
        throw new Error('Raw-camera guidance framebuffer is incomplete.');
      }

      gl.bindBuffer(gl.ARRAY_BUFFER, buffer);
      gl.bufferData(gl.ARRAY_BUFFER, new Float32Array([
        -1, -1, 1, -1, -1, 1,
        -1, 1, 1, -1, 1, 1,
      ]), gl.STATIC_DRAW);

      // A private VAO avoids touching the XR renderer's vertex-attrib state on
      // WebGL2. WebGL1 is protected by the state guard on each capture call.
      if (gl2 !== null && vertexArray !== null) {
        gl2.bindVertexArray(vertexArray);
        gl.bindBuffer(gl.ARRAY_BUFFER, buffer);
        gl.enableVertexAttribArray(positionLocation);
        gl.vertexAttribPointer(positionLocation, 2, gl.FLOAT, false, 0, 0);
      }
    } catch (error) {
      if (gl2 !== null && vertexArray !== null) gl2.deleteVertexArray(vertexArray);
      gl.deleteProgram(program);
      gl.deleteFramebuffer(framebuffer);
      gl.deleteTexture(texture);
      gl.deleteBuffer(buffer);
      throw error;
    } finally {
      restoreWebGlState(gl, positionLocation, previous);
    }

    // WebGL2 gets a non-blocking PBO ring. Failure is advisory: old/limited
    // implementations still retain the WebGL1-style synchronous fallback.
    let asyncReadback: NonBlockingRgbaReadback<CameraReadbackMetadata> | null = null;
    if (gl2 !== null) {
      try { asyncReadback = new NonBlockingRgbaReadback(gl2, width, height, 3, tagProfile); }
      catch { asyncReadback = null; }
    }
    this.asyncReadback = asyncReadback;
  }

  get usesNonBlockingReadback(): boolean { return this.asyncReadback !== null; }
  get tagReadbackMode(): TagReadbackMode { return this.usesNonBlockingReadback ? 'nonblocking' : 'synchronous'; }

  /**
   * Poll a previously queued WebGL2 PBO without waiting. The ring itself touches
   * no GL binding while the oldest fence is unsignalled and preserves only the
   * PIXEL_PACK_BUFFER binding when a completed readback actually needs it. This
   * method is therefore safe to call every XR RAF without a full state snapshot.
   */
  pollReady(): RgbDepthGuidanceFrame | null {
    if (this.disposed || this.asyncReadback === null) return null;
    const ready = this.asyncReadback.poll();
    return ready === null ? null : buildGuidance(ready.pixels, ready.metadata, this.width, this.height);
  }

  /** Drain the tag readback ring without building luma, Sobel, or gradient planes. */
  pollReadyTag(): TagCameraFrame | null {
    if (this.disposed || this.asyncReadback === null) return null;
    const ready = this.asyncReadback.poll(this.freshTagBuffer);
    return ready === null ? null : buildTagFrame(ready.pixels, ready.metadata, this.width, this.height);
  }

  /* the finished readback is written straight into the buffer that goes to the worker: no second copy */
  private readonly freshTagBuffer = (): Uint8Array => new Uint8Array(this.width * this.height * 4);

  capture(
    binding: XrWebGlBindingLike,
    view: XrCameraViewLike,
    capturedAtMs: number,
    spatialEpoch?: number,
  ): RgbDepthGuidanceFrame | null {
    if (this.disposed || view.camera == null) return null;
    const cameraTexture = binding.getCameraImage(view.camera);
    if (cameraTexture === null) return null;

    const gl = this.gl;
    const gl2 = webGl2Context(gl);
    const previous = captureWebGlState(gl, this.positionLocation);
    const previousRaster = captureWebGlRasterState(gl);
    const metadata = captureMetadata(view, capturedAtMs, spatialEpoch);

    try {
      // Standalone callers that do not poll per RAF can still harvest an older
      // completed frame here. The production runtime normally drains it earlier.
      const ready = this.asyncReadback?.poll() ?? null;

      gl.bindFramebuffer(gl.FRAMEBUFFER, this.framebuffer);
      gl.viewport(0, 0, this.width, this.height);
      gl.useProgram(this.program);
      if (gl2 !== null && this.vertexArray !== null) {
        gl2.bindVertexArray(this.vertexArray);
      } else {
        gl.bindBuffer(gl.ARRAY_BUFFER, this.vertexBuffer);
        gl.enableVertexAttribArray(this.positionLocation);
        gl.vertexAttribPointer(this.positionLocation, 2, gl.FLOAT, false, 0, 0);
      }
      gl.activeTexture(gl.TEXTURE0);
      gl.bindTexture(gl.TEXTURE_2D, cameraTexture);
      gl.uniform1i(this.samplerLocation, 0);
      setWebGlCopyRasterState(gl);
      gl.drawArrays(gl.TRIANGLES, 0, 6);

      if (this.asyncReadback !== null) {
        // Advisory RGB may be dropped when all PBOs are still in flight. Never
        // block physical depth fusion just to obtain a visual guidance frame.
        this.asyncReadback.enqueue(metadata);
        return ready === null ? null : buildGuidance(ready.pixels, ready.metadata, this.width, this.height);
      }

      gl.readPixels(0, 0, this.width, this.height, gl.RGBA, gl.UNSIGNED_BYTE, this.pixels);
      return buildGuidance(this.pixels, metadata, this.width, this.height);
    } finally {
      restoreWebGlState(gl, this.positionLocation, previous);
      restoreWebGlRasterState(gl, previousRaster);
    }
  }

  /** Capture the high-resolution tag path into its transferable RGBA buffer. */
  captureTag(
    binding: XrWebGlBindingLike,
    view: XrCameraViewLike,
    capturedAtMs: number,
    spatialEpoch?: number,
  ): TagCameraFrame | null {
    if (this.disposed || view.camera == null) return null;
    const setupStarted = this.tagProfile === undefined ? 0 : performance.now();
    const cameraTexture = binding.getCameraImage(view.camera);
    if (cameraTexture === null) {
      this.tagProfile?.record('cameraUnavailable');
      return null;
    }

    const gl = this.gl;
    const gl2 = webGl2Context(gl);
    const previous = captureWebGlState(gl, this.positionLocation);
    const previousRaster = captureWebGlRasterState(gl);
    const metadata = captureMetadata(view, capturedAtMs, spatialEpoch);
    this.tagProfile?.record('cameraSetup', performance.now() - setupStarted);

    try {
      const ready = this.asyncReadback?.poll(this.freshTagBuffer) ?? null;
      const blitStarted = this.tagProfile === undefined ? 0 : performance.now();
      gl.bindFramebuffer(gl.FRAMEBUFFER, this.framebuffer);
      gl.viewport(0, 0, this.width, this.height);
      gl.useProgram(this.program);
      if (gl2 !== null && this.vertexArray !== null) {
        gl2.bindVertexArray(this.vertexArray);
      } else {
        gl.bindBuffer(gl.ARRAY_BUFFER, this.vertexBuffer);
        gl.enableVertexAttribArray(this.positionLocation);
        gl.vertexAttribPointer(this.positionLocation, 2, gl.FLOAT, false, 0, 0);
      }
      gl.activeTexture(gl.TEXTURE0);
      gl.bindTexture(gl.TEXTURE_2D, cameraTexture);
      gl.uniform1i(this.samplerLocation, 0);
      setWebGlCopyRasterState(gl);
      gl.drawArrays(gl.TRIANGLES, 0, 6);
      this.tagProfile?.record('blit', performance.now() - blitStarted);

      if (this.asyncReadback !== null) {
        this.asyncReadback.enqueue(metadata);
        return ready === null ? null : buildTagFrame(ready.pixels, ready.metadata, this.width, this.height);
      }
      const owned = this.freshTagBuffer();
      gl.readPixels(0, 0, this.width, this.height, gl.RGBA, gl.UNSIGNED_BYTE, owned);
      return buildTagFrame(owned, metadata, this.width, this.height);
    } finally {
      const restoreStarted = this.tagProfile === undefined ? 0 : performance.now();
      restoreWebGlState(gl, this.positionLocation, previous);
      restoreWebGlRasterState(gl, previousRaster);
      this.tagProfile?.record('restoreState', performance.now() - restoreStarted);
    }
  }

  dispose(): void {
    if (this.disposed) return;
    this.disposed = true;
    this.asyncReadback?.dispose();
    const gl2 = webGl2Context(this.gl);
    if (gl2 !== null && this.vertexArray !== null) gl2.deleteVertexArray(this.vertexArray);
    this.gl.deleteProgram(this.program);
    this.gl.deleteFramebuffer(this.framebuffer);
    this.gl.deleteTexture(this.targetTexture);
    this.gl.deleteBuffer(this.vertexBuffer);
  }
}
