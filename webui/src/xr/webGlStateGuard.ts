import { WebGlStateTracker, type VertexAttribState } from './webGlStateTracker';

/* Saving and restoring around a pass reads the tracked state: no blocking query of the context is made here. */
export type VertexAttribSnapshot = VertexAttribState;

export interface WebGlStateSnapshot {
  framebuffer: WebGLFramebuffer | null;
  readFramebuffer: WebGLFramebuffer | null;
  drawFramebuffer: WebGLFramebuffer | null;
  viewport: Int32Array;
  program: WebGLProgram | null;
  arrayBuffer: WebGLBuffer | null;
  pixelPackBuffer: WebGLBuffer | null;
  activeTexture: number;
  activeTextureBinding2D: WebGLTexture | null;
  texture0Binding2D: WebGLTexture | null;
  vertexArray: WebGLVertexArrayObject | null;
  vertexAttrib: VertexAttribSnapshot | null;
}

type Gl = WebGLRenderingContext | WebGL2RenderingContext;

function isWebGl2(gl: Gl): gl is WebGL2RenderingContext {
  return typeof (gl as WebGL2RenderingContext).bindVertexArray === 'function' &&
    typeof (gl as WebGL2RenderingContext).READ_FRAMEBUFFER_BINDING === 'number';
}

/** Capture only state modified by RawCameraGuidanceCapture. */
export function captureWebGlState(gl: Gl, vertexAttribLocation: number): WebGlStateSnapshot {
  const state = WebGlStateTracker.of(gl);
  const activeTexture = state.activeTexture;
  return {
    framebuffer: state.framebuffer,
    readFramebuffer: state.readFramebuffer,
    drawFramebuffer: state.drawFramebuffer,
    viewport: state.viewport,
    program: state.program,
    arrayBuffer: state.arrayBuffer,
    pixelPackBuffer: state.pixelPackBuffer,
    activeTexture,
    activeTextureBinding2D: state.texture2D(activeTexture),
    texture0Binding2D: state.texture2D(gl.TEXTURE0),
    vertexArray: state.vertexArray,
    vertexAttrib: isWebGl2(gl) || vertexAttribLocation < 0 ? null : state.attribute(vertexAttribLocation),
  };
}

export interface WebGlRasterStateSnapshot {
  blendEnabled: boolean;
  depthTestEnabled: boolean;
  depthMask: boolean;
  scissorEnabled: boolean;
  cullFaceEnabled: boolean;
  stencilTestEnabled: boolean;
  colorMask: readonly [boolean, boolean, boolean, boolean];
}

/** Capture the raster bits changed by the camera-copy pass. */
export function captureWebGlRasterState(gl: Gl): WebGlRasterStateSnapshot {
  const state = WebGlStateTracker.of(gl);
  return {
    blendEnabled: state.capability(gl.BLEND),
    depthTestEnabled: state.capability(gl.DEPTH_TEST),
    depthMask: state.depthMask,
    scissorEnabled: state.capability(gl.SCISSOR_TEST),
    cullFaceEnabled: state.capability(gl.CULL_FACE),
    stencilTestEnabled: state.capability(gl.STENCIL_TEST),
    colorMask: state.colorMask,
  };
}

export function restoreWebGlRasterState(gl: Gl, snapshot: WebGlRasterStateSnapshot): void {
  if (snapshot.blendEnabled) gl.enable(gl.BLEND); else gl.disable(gl.BLEND);
  if (snapshot.depthTestEnabled) gl.enable(gl.DEPTH_TEST); else gl.disable(gl.DEPTH_TEST);
  gl.depthMask(snapshot.depthMask);
  if (snapshot.scissorEnabled) gl.enable(gl.SCISSOR_TEST); else gl.disable(gl.SCISSOR_TEST);
  if (snapshot.cullFaceEnabled) gl.enable(gl.CULL_FACE); else gl.disable(gl.CULL_FACE);
  if (snapshot.stencilTestEnabled) gl.enable(gl.STENCIL_TEST); else gl.disable(gl.STENCIL_TEST);
  gl.colorMask(snapshot.colorMask[0], snapshot.colorMask[1], snapshot.colorMask[2], snapshot.colorMask[3]);
}

/** Establish the raster state needed for an exact camera-texture copy. */
export function setWebGlCopyRasterState(gl: Gl): void {
  gl.disable(gl.BLEND);
  gl.disable(gl.DEPTH_TEST);
  gl.disable(gl.SCISSOR_TEST);
  gl.disable(gl.STENCIL_TEST);
  gl.disable(gl.CULL_FACE);
  gl.colorMask(true, true, true, true);
  gl.depthMask(true);
}

export interface WebGlDrawStateSnapshot {
  state: WebGlStateSnapshot;
  raster: WebGlRasterStateSnapshot;
  blendSrcRgb: number;
  blendDstRgb: number;
  blendSrcAlpha: number;
  blendDstAlpha: number;
  blendEquationRgb: number;
  blendEquationAlpha: number;
  depthFunc: number;
  attributes: readonly { location: number; snapshot: VertexAttribSnapshot | null }[];
}

/** Capture vertex attributes as well as the shared draw state the coverage renderer mutates. */
export function captureWebGlDrawState(gl: Gl, locations: readonly number[]): WebGlDrawStateSnapshot {
  const tracker = WebGlStateTracker.of(gl);
  const blend = tracker.blend;
  return {
    state: captureWebGlState(gl, -1),
    raster: captureWebGlRasterState(gl),
    blendSrcRgb: blend.srcRgb,
    blendDstRgb: blend.dstRgb,
    blendSrcAlpha: blend.srcAlpha,
    blendDstAlpha: blend.dstAlpha,
    blendEquationRgb: blend.equationRgb,
    blendEquationAlpha: blend.equationAlpha,
    depthFunc: tracker.depthFunc,
    attributes: locations.map((location) => ({ location, snapshot: location < 0 ? null : tracker.attribute(location) })),
  };
}

/** Restore the prior VAO before replaying its attribute pointers and enable bits. */
export function restoreWebGlDrawState(gl: Gl, snapshot: WebGlDrawStateSnapshot): void {
  const gl2 = isWebGl2(gl) ? gl : null;
  if (gl2 !== null) gl2.bindVertexArray(snapshot.state.vertexArray);
  for (const attribute of snapshot.attributes) restoreAttrib(gl, attribute.location, attribute.snapshot);
  restoreWebGlState(gl, -1, snapshot.state);
  restoreWebGlRasterState(gl, snapshot.raster);
  gl.blendFuncSeparate(snapshot.blendSrcRgb, snapshot.blendDstRgb, snapshot.blendSrcAlpha, snapshot.blendDstAlpha);
  gl.blendEquationSeparate(snapshot.blendEquationRgb, snapshot.blendEquationAlpha);
  gl.depthFunc(snapshot.depthFunc);
}

function restoreAttrib(
  gl: WebGLRenderingContext,
  location: number,
  snapshot: VertexAttribSnapshot | null,
): void {
  if (location < 0 || snapshot === null) return;
  if (snapshot.buffer !== null) {
    gl.bindBuffer(gl.ARRAY_BUFFER, snapshot.buffer);
    gl.vertexAttribPointer(
      location,
      snapshot.size,
      snapshot.type,
      snapshot.normalized,
      snapshot.stride,
      snapshot.offset,
    );
  }
  if (snapshot.enabled) gl.enableVertexAttribArray(location);
  else gl.disableVertexAttribArray(location);
}

/** Restore all state captured above, including non-zero active texture units. */
export function restoreWebGlState(gl: Gl, vertexAttribLocation: number, snapshot: WebGlStateSnapshot): void {
  const gl2 = isWebGl2(gl) ? gl : null;

  gl.activeTexture(gl.TEXTURE0);
  gl.bindTexture(gl.TEXTURE_2D, snapshot.texture0Binding2D);
  if (snapshot.activeTexture !== gl.TEXTURE0) {
    gl.activeTexture(snapshot.activeTexture);
    gl.bindTexture(gl.TEXTURE_2D, snapshot.activeTextureBinding2D);
  } else {
    gl.activeTexture(snapshot.activeTexture);
  }

  if (gl2 !== null) {
    gl2.bindVertexArray(snapshot.vertexArray);
    gl2.bindFramebuffer(gl2.READ_FRAMEBUFFER, snapshot.readFramebuffer);
    gl2.bindFramebuffer(gl2.DRAW_FRAMEBUFFER, snapshot.drawFramebuffer);
    gl2.bindBuffer(gl2.PIXEL_PACK_BUFFER, snapshot.pixelPackBuffer);
  } else {
    restoreAttrib(gl, vertexAttribLocation, snapshot.vertexAttrib);
    gl.bindFramebuffer(gl.FRAMEBUFFER, snapshot.framebuffer);
  }
  gl.bindBuffer(gl.ARRAY_BUFFER, snapshot.arrayBuffer);
  gl.useProgram(snapshot.program);
  gl.viewport(snapshot.viewport[0], snapshot.viewport[1], snapshot.viewport[2], snapshot.viewport[3]);
}

export function webGl2Context(gl: Gl): WebGL2RenderingContext | null {
  return isWebGl2(gl) ? gl : null;
}
