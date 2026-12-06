import { LIVE_MESH_MAX_TRIANGLES } from './liveMeshCore';
import { blockKey, type LiveMeshBlockResult } from './liveMeshBlocks';
import { captureWebGlDrawState, restoreWebGlDrawState } from './webGlStateGuard';
import { WebGlStateTracker } from './webGlStateTracker';
import {
  compileShader, isWebGl2, multiplyMat4, rigidInverse,
  type CoverageRenderLayer, type CoverageRenderView,
} from './liveCoverageRenderer';

type GlContext = WebGLRenderingContext | WebGL2RenderingContext;

/**
 * Opacity of the live mesh. The XR layer's framebuffer is transparent and the compositor puts it over the camera (WebXR AR module), so the renderer
 * writes the premultiplied pixel (colour x alpha, alpha) DIRECTLY, without blending: a pixel covered by one triangle or by a thousand shows exactly this
 * opacity. Blending here would also blend the alpha channel and leave about alpha squared on a transparent buffer.
 */
export const LIVE_MESH_ALPHA = 0.10;
/** The most opaque the meshes may make any pixel; with direct writes it is simply the larger of their alphas. */
export const MESH_OVERLAY_OPACITY_BUDGET = 0.25;

export interface LiveMeshStyle { color: readonly [number, number, number]; alpha: number }
/** The mesh being built now: cool blue. */
export const LIVE_MESH_STYLE: LiveMeshStyle = { color: [0.30, 0.78, 1.0], alpha: LIVE_MESH_ALPHA };
/** The mesh of the saved scan drawn over a Continue: warm amber, fainter, so it reads as "already there" next to the blue one being built. */
export const REFERENCE_MESH_STYLE: LiveMeshStyle = { color: [1.0, 0.72, 0.28], alpha: 0.08 };

/** The blue mesh drawn as a wireframe: the fill is all but gone, the triangle edges and the vertices carry the picture. */
export const LIVE_MESH_WIRE_STYLE: LiveMeshStyle = { color: [0.30, 0.78, 1.0], alpha: 0.035 };
/**
 * Light-blue edges (two passes one pixel apart: about 2 px) and round vertices (6 px) of the wireframe. They are thin marks over the camera, not a filled
 * layer, so they are more opaque than the fill budget allows a surface to be; the fill under them stays all but transparent.
 */
export const LIVE_MESH_EDGE_COLOR: readonly [number, number, number] = [0.62, 0.88, 1.0];
export const LIVE_MESH_EDGE_ALPHA = 0.55;
export const LIVE_MESH_VERTEX_ALPHA = 0.9;
export const LIVE_MESH_VERTEX_PIXELS = 6;
export const LIVE_MESH_EDGE_PASS_PIXELS = 1;

export interface LiveMeshRendererOptions {
  style?: LiveMeshStyle;
  /** Edges and vertices over a near-transparent fill. WebGL2 only (one reusable index buffer and a VAO of its own); elsewhere the plain fill is drawn. */
  wire?: boolean;
}

/** One block's slot in the arena: floats [offset, offset + capacity) are its triangles (`used` of them), the rest of the slot is zero (degenerate, draws nothing). */
interface BlockSlot { version: number; offset: number; capacity: number; used: number }
/** The arena holds the budget plus room for blocks that grew into a new slot; when it is full the blocks are packed again. */
const ARENA_TRIANGLES = Math.ceil(LIVE_MESH_MAX_TRIANGLES * 1.5 / 2) * 2;
const FLOATS_PER_TRIANGLE = 9;
/** The store emits a quad as two triangles in a fixed order; slots hold whole quads so the wireframe indices (per quad) line up with every slot. */
const FLOATS_PER_QUAD = 18;
/** The edges are drawn twice, the second time one pixel to the right and up, which makes them about 2 px wide without leaving the basic line primitive. */
const EDGE_PASSES: ReadonlyArray<readonly [number, number]> = [[0, 0], [1, 1]];

export interface BlockUploadReport { uploadedBytes: number; uploads: number; compacted: boolean; blocks: number }

type ProgramKind = 'fill' | 'edge' | 'point';

function createProgram(gl: GlContext, style: LiveMeshStyle, kind: ProgramKind = 'fill'): WebGLProgram {
  const webGl2 = isWebGl2(gl);
  const premultiplied = `vec4(${[...style.color.map((v) => v * style.alpha), style.alpha].map((v) => v.toFixed(5)).join(', ')})`;
  const pointSize = kind === 'point' ? ` gl_PointSize = ${LIVE_MESH_VERTEX_PIXELS.toFixed(1)};` : '';
  const round = kind === 'point' ? ' vec2 d = gl_PointCoord - vec2(0.5); if (dot(d, d) > 0.25) discard;' : '';
  const shift = kind === 'edge' ? ' gl_Position.xy += u_shift * gl_Position.w;' : '';
  const shiftUniform = kind === 'edge' ? ' uniform vec2 u_shift;' : '';
  const vertexSource = webGl2
    ? `#version 300 es
      precision highp float; in vec3 a_position; uniform mat4 u_view_projection;${shiftUniform}
      invariant gl_Position;
      void main() { gl_Position = u_view_projection * vec4(a_position, 1.0);${shift}${pointSize} }`
    : `precision highp float; attribute vec3 a_position; uniform mat4 u_view_projection;${shiftUniform}
      invariant gl_Position;
      void main() { gl_Position = u_view_projection * vec4(a_position, 1.0);${shift}${pointSize} }`;
  const fragmentSource = webGl2
    ? `#version 300 es
      precision mediump float; out vec4 out_color;
      void main() {${round} out_color = ${premultiplied}; }`
    : `precision mediump float;
      void main() {${round} gl_FragColor = ${premultiplied}; }`;
  const vertex = compileShader(gl, gl.VERTEX_SHADER, vertexSource);
  const fragment = compileShader(gl, gl.FRAGMENT_SHADER, fragmentSource);
  const program = gl.createProgram();
  if (program === null) { gl.deleteShader(vertex); gl.deleteShader(fragment); throw new Error('Unable to allocate live-mesh WebGL program.'); }
  gl.attachShader(program, vertex); gl.attachShader(program, fragment);
  gl.bindAttribLocation(program, 0, 'a_position');
  gl.linkProgram(program);
  gl.deleteShader(vertex); gl.deleteShader(fragment);
  if (!gl.getProgramParameter(program, gl.LINK_STATUS)) {
    const log = gl.getProgramInfoLog(program) ?? 'unknown link error';
    gl.deleteProgram(program);
    throw new Error(`Live-mesh program link failed: ${log}`);
  }
  return program;
}

/**
 * Translucent triangles over the camera. Each covered pixel is written once with the mesh's premultiplied value, whatever overlaps there; draw order
 * decides between two meshes (the saved scan's first, the live one over it; the coverage guide is drawn after both). The depth buffer is tested, so
 * anything that put real depth there still occludes the mesh, and is never written, so the mesh occludes nothing. Double-sided: the live normals are not
 * trusted to face the camera.
 */
export class LiveMeshRenderer {
  private readonly program: WebGLProgram;
  private readonly buffer: WebGLBuffer;
  private readonly positionLocation: number;
  private readonly matrixLocation: WebGLUniformLocation;
  private readonly viewMatrix = new Float32Array(16);
  private readonly viewProjection = new Float32Array(16);
  private vertexCount = 0;
  /** Block mode: one GPU buffer with a slot per block (applyBlocks); `arena` is the CPU copy of what the GPU holds. */
  private arena: Float32Array | null = null;
  private arenaAllocated = false;
  private arenaUsed = 0;
  private readonly slots = new Map<number, BlockSlot>();
  private freeSlots: Array<{ offset: number; capacity: number }> = [];
  private liveTriangles = 0;
  /** CPU time of the last render(): saving, setting and restoring state, and apart from it handing over the draw calls. */
  readonly lastTiming = { stateMs: 0, drawMs: 0 };

  readonly style: LiveMeshStyle;
  /** Wireframe resources (WebGL2 only): programs for the edges and the vertices, a VAO of this renderer's own, and one static index buffer of edge pairs. */
  private wire: { edgeProgram: WebGLProgram; pointProgram: WebGLProgram; edgeMatrix: WebGLUniformLocation; edgeShift: WebGLUniformLocation; pointMatrix: WebGLUniformLocation; fillVao: WebGLVertexArrayObject; edgeVao: WebGLVertexArrayObject; pointVao: WebGLVertexArrayObject; edgeIndices: WebGLBuffer; pointIndices: WebGLBuffer } | null = null;
  /** The drawn parts of the buffer as [first vertex, vertex count]: the used part of every slot, never the empty rest of one. */
  private ranges: Array<[number, number]> = [];

  constructor(private readonly gl: GlContext, options: LiveMeshRendererOptions = {}) {
    const wired = options.wire === true && isWebGl2(gl);
    this.style = options.style ?? (wired ? LIVE_MESH_WIRE_STYLE : LIVE_MESH_STYLE);
    this.program = createProgram(gl, this.style);
    const buffer = gl.createBuffer();
    const matrix = gl.getUniformLocation(this.program, 'u_view_projection');
    this.positionLocation = gl.getAttribLocation(this.program, 'a_position');
    if (buffer === null || matrix === null || this.positionLocation < 0) {
      if (buffer !== null) gl.deleteBuffer(buffer);
      gl.deleteProgram(this.program);
      throw new Error('Live-mesh WebGL resources are unavailable.');
    }
    this.buffer = buffer;
    this.matrixLocation = matrix;
    if (wired) this.wire = this.createWire(gl as WebGL2RenderingContext);
  }

  private createWire(gl: WebGL2RenderingContext): LiveMeshRenderer['wire'] {
    const edgeProgram = createProgram(gl, { color: LIVE_MESH_EDGE_COLOR, alpha: LIVE_MESH_EDGE_ALPHA }, 'edge');
    const pointProgram = createProgram(gl, { color: LIVE_MESH_EDGE_COLOR, alpha: LIVE_MESH_VERTEX_ALPHA }, 'point');
    const edgeMatrix = gl.getUniformLocation(edgeProgram, 'u_view_projection');
    const edgeShift = gl.getUniformLocation(edgeProgram, 'u_shift');
    const pointMatrix = gl.getUniformLocation(pointProgram, 'u_view_projection');
    const fillVao = gl.createVertexArray(); const edgeVao = gl.createVertexArray(); const pointVao = gl.createVertexArray();
    const edgeIndices = gl.createBuffer(); const pointIndices = gl.createBuffer();
    if (edgeMatrix === null || edgeShift === null || pointMatrix === null || fillVao === null || edgeVao === null || pointVao === null || edgeIndices === null || pointIndices === null) {
      gl.deleteProgram(edgeProgram); gl.deleteProgram(pointProgram);
      for (const vao of [fillVao, edgeVao, pointVao]) if (vao !== null) gl.deleteVertexArray(vao);
      for (const buffer of [edgeIndices, pointIndices]) if (buffer !== null) gl.deleteBuffer(buffer);
      return null;   // the plain fill is drawn
    }
    /* A quad is six consecutive vertices [c0 c1 c2, c0 c2 c3]. Drawn once per quad: its two low sides (c0-c1, c3-c0), which on the grid of quads is every grid
       line exactly once and never the diagonal, and its corner c0, which is every grid vertex exactly once. Static: nothing is prepared when geometry changes. */
    const quads = ARENA_TRIANGLES / 2;
    const edges = new Uint32Array(quads * 4); const corners = new Uint32Array(quads);
    for (let q = 0; q < quads; q += 1) { const b = q * 6; edges.set([b, b + 1, b + 5, b + 3], q * 4); corners[q] = b; }
    const tracker = WebGlStateTracker.of(gl);
    const previousVao = tracker.vertexArray; const previousArray = tracker.arrayBuffer;
    try {
      for (const [vao, indices, data] of [[fillVao, null, null], [edgeVao, edgeIndices, edges], [pointVao, pointIndices, corners]] as const) {
        gl.bindVertexArray(vao);
        gl.bindBuffer(gl.ARRAY_BUFFER, this.buffer);
        gl.enableVertexAttribArray(0);
        gl.vertexAttribPointer(0, 3, gl.FLOAT, false, 0, 0);
        if (indices !== null && data !== null) { gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, indices); gl.bufferData(gl.ELEMENT_ARRAY_BUFFER, data, gl.STATIC_DRAW); }
      }
    } finally { gl.bindVertexArray(previousVao); gl.bindBuffer(gl.ARRAY_BUFFER, previousArray); }
    return { edgeProgram, pointProgram, edgeMatrix, edgeShift, pointMatrix, fillVao, edgeVao, pointVao, edgeIndices, pointIndices };
  }

  /** The used part of every slot (the legacy whole-buffer mode: all of it), merged where slots touch. Computed when the geometry changes, never per frame. */
  private refreshRanges(): void {
    if (this.arena === null) { this.ranges = this.vertexCount > 0 ? [[0, this.vertexCount]] : []; return; }
    const used = [...this.slots.values()].filter((slot) => slot.used > 0).map((slot): [number, number] => [slot.offset / 3, (slot.offset + slot.used) / 3]).sort((a, b) => a[0] - b[0]);
    const merged: Array<[number, number]> = [];
    for (const [from, to] of used) {
      const last = merged[merged.length - 1];
      if (last !== undefined && from <= last[1]) last[1] = Math.max(last[1], to); else merged.push([from, to]);
    }
    this.ranges = merged.map(([from, to]) => [from, to - from]);
  }

  get triangleCount(): number { return this.arena === null ? this.vertexCount / 3 : this.liveTriangles; }
  get blockCount(): number { return this.slots.size; }

  /** The triangles and version of every block held, in the WebXR frame (views into the arena: read them, do not keep them). */
  blocks(): ReadonlyMap<number, { version: number; triangles: Float32Array }> {
    const out = new Map<number, { version: number; triangles: Float32Array }>();
    if (this.arena === null) return out;
    for (const [key, slot] of this.slots) out.set(key, { version: slot.version, triangles: this.arena.subarray(slot.offset, slot.offset + slot.used) });
    return out;
  }

  /**
   * Applies the blocks that changed and leaves every other block exactly where it is: no block is removed or rewritten unless it is named. A block is
   * written into its own slot when it still fits (a block that did not change costs nothing), otherwise into a new one, and only the slots touched are
   * uploaded. The previous mesh keeps being drawn from the same buffer while this happens.
   */
  applyBlocks(result: LiveMeshBlockResult): BlockUploadReport {
    const gl = this.gl;
    const report: BlockUploadReport = { uploadedBytes: 0, uploads: 0, compacted: false, blocks: 0 };
    if (this.arena === null) this.arena = new Float32Array(ARENA_TRIANGLES * FLOATS_PER_TRIANGLE);
    const arena = this.arena;
    const dirty: Array<[number, number]> = [];
    const previous = WebGlStateTracker.of(gl).arrayBuffer;
    let rewriteAll = false;
    const usedBefore = this.arenaUsed;
    if (result.reset) {
      this.slots.clear(); this.freeSlots = []; arena.fill(0, 0, this.arenaUsed); this.arenaUsed = 0; this.liveTriangles = 0; this.vertexCount = 0;
      rewriteAll = true;
    }
    const zero = (offset: number, capacity: number): void => { arena.fill(0, offset, offset + capacity); dirty.push([offset, offset + capacity]); };
    for (let i = 0; i < result.removed.length; i += 3) {
      const key = blockKey(result.removed[i], result.removed[i + 1], result.removed[i + 2]);
      const slot = this.slots.get(key);
      if (slot === undefined) continue;
      zero(slot.offset, slot.capacity); this.freeSlots.push({ offset: slot.offset, capacity: slot.capacity });
      this.liveTriangles -= slot.used / FLOATS_PER_TRIANGLE; this.slots.delete(key);
    }
    for (let i = 0; i < result.updatedMeta.length; i += 6) {
      const key = blockKey(result.updatedMeta[i], result.updatedMeta[i + 1], result.updatedMeta[i + 2]);
      const version = result.updatedMeta[i + 3];
      const floats = result.updatedMeta[i + 5];
      const source = result.triangles.subarray(result.updatedMeta[i + 4], result.updatedMeta[i + 4] + floats);
      let slot = this.slots.get(key);
      if (slot !== undefined && floats > slot.capacity) {
        zero(slot.offset, slot.capacity); this.freeSlots.push({ offset: slot.offset, capacity: slot.capacity });
        this.liveTriangles -= slot.used / FLOATS_PER_TRIANGLE; this.slots.delete(key); slot = undefined;
      }
      if (slot === undefined) {
        const spare = Math.ceil(floats * 1.25 / FLOATS_PER_QUAD) * FLOATS_PER_QUAD;
        const reuse = this.freeSlots.findIndex((free) => free.capacity >= floats && free.capacity <= spare * 2);
        let offset: number; let capacity: number;
        if (reuse >= 0) { ({ offset, capacity } = this.freeSlots.splice(reuse, 1)[0]); }
        else {
          offset = this.arenaUsed; capacity = spare;
          if (offset + capacity > arena.length) { this.compact(); report.compacted = true; rewriteAll = true; offset = this.arenaUsed; if (offset + capacity > arena.length) continue; }
          this.arenaUsed = offset + capacity;
        }
        slot = { version, offset, capacity, used: 0 };
        this.slots.set(key, slot);
      } else this.liveTriangles -= slot.used / FLOATS_PER_TRIANGLE;
      arena.set(source, slot.offset);
      if (floats < slot.capacity) arena.fill(0, slot.offset + floats, slot.offset + slot.capacity);
      slot.used = floats; slot.version = version; this.liveTriangles += floats / FLOATS_PER_TRIANGLE;
      dirty.push([slot.offset, slot.offset + slot.capacity]); report.blocks += 1;
    }
    this.vertexCount = this.arenaUsed / 3;
    this.refreshRanges();
    try {
      gl.bindBuffer(gl.ARRAY_BUFFER, this.buffer);
      if (!this.arenaAllocated) { gl.bufferData(gl.ARRAY_BUFFER, arena.byteLength, gl.DYNAMIC_DRAW); this.arenaAllocated = true; report.uploadedBytes += 0; }
      const ranges = rewriteAll ? [[0, Math.max(usedBefore, this.arenaUsed)] as [number, number]] : coalesce(dirty.filter(([a, b]) => b > a));
      for (const [from, to] of ranges) {
        gl.bufferSubData(gl.ARRAY_BUFFER, from * 4, arena.subarray(from, to));
        report.uploadedBytes += (to - from) * 4; report.uploads += 1;
      }
    } finally { gl.bindBuffer(gl.ARRAY_BUFFER, previous); }
    return report;
  }

  /** Packs the blocks one after the other (only when the arena is full): every slot moves, so everything is uploaded again. */
  private compact(): void {
    const arena = this.arena!;
    const entries = [...this.slots.entries()].map(([key, slot]) => ({ key, slot, data: arena.slice(slot.offset, slot.offset + slot.used) }));
    arena.fill(0, 0, this.arenaUsed);
    let offset = 0;
    for (const { slot, data } of entries) {
      const capacity = Math.ceil(data.length * 1.25 / FLOATS_PER_QUAD) * FLOATS_PER_QUAD;
      arena.set(data, offset); slot.offset = offset; slot.capacity = Math.max(capacity, data.length); offset += slot.capacity;
    }
    this.arenaUsed = offset; this.freeSlots = [];
  }

  update(trianglesXr: Float32Array, triangleCount: number): void {
    this.arena = null; this.arenaAllocated = false; this.slots.clear(); this.freeSlots = []; this.arenaUsed = 0; this.liveTriangles = 0;
    this.vertexCount = triangleCount * 3;
    this.refreshRanges();
    const gl = this.gl;
    const previous = WebGlStateTracker.of(gl).arrayBuffer;
    try {
      gl.bindBuffer(gl.ARRAY_BUFFER, this.buffer);
      gl.bufferData(gl.ARRAY_BUFFER, trianglesXr.subarray(0, this.vertexCount * 3), gl.DYNAMIC_DRAW);
    } finally { gl.bindBuffer(gl.ARRAY_BUFFER, previous); }
  }

  clear(): void {
    this.vertexCount = 0; this.liveTriangles = 0; this.arenaUsed = 0; this.slots.clear(); this.freeSlots = [];
    if (this.arena !== null) this.arena.fill(0);
    this.ranges = [];
  }

  render(layer: CoverageRenderLayer, views: readonly CoverageRenderView[]): void {
    /* Drawn in EVERY XR frame, whatever the pressure: the framebuffer is cleared each frame, so a skipped frame would show no mesh and flicker. */
    if (this.vertexCount <= 0) return;
    const gl = this.gl;
    const started = performance.now();
    let drawStarted = started, drawEnded = started;
    const previous = captureWebGlDrawState(gl, [this.positionLocation]);
    try {
      gl.useProgram(this.program);
      gl.disable(gl.BLEND);
      gl.enable(gl.DEPTH_TEST); gl.depthFunc(gl.LEQUAL); gl.depthMask(false);
      gl.colorMask(true, true, true, true);
      gl.disable(gl.STENCIL_TEST);
      gl.disable(gl.CULL_FACE);
      const wire = this.wire;
      if (wire !== null) (gl as WebGL2RenderingContext).bindVertexArray(wire.fillVao);
      else {
        gl.bindBuffer(gl.ARRAY_BUFFER, this.buffer);
        gl.enableVertexAttribArray(this.positionLocation);
        gl.vertexAttribPointer(this.positionLocation, 3, gl.FLOAT, false, 0, 0);
      }
      drawStarted = performance.now();
      for (const view of views) {
        const viewport = layer.getViewport(view);
        gl.viewport(viewport.x, viewport.y, viewport.width, viewport.height);
        if (!rigidInverse(view.transform.matrix, this.viewMatrix)) continue;
        if (!multiplyMat4(view.projectionMatrix, this.viewMatrix, this.viewProjection)) continue;
        if (wire !== null) gl.useProgram(this.program);
        gl.uniformMatrix4fv(this.matrixLocation, false, this.viewProjection);
        gl.drawArrays(gl.TRIANGLES, 0, this.vertexCount);
        if (wire === null) continue;
        const gl2 = gl as WebGL2RenderingContext;
        const stepX = (2 * LIVE_MESH_EDGE_PASS_PIXELS) / Math.max(1, viewport.width); const stepY = (2 * LIVE_MESH_EDGE_PASS_PIXELS) / Math.max(1, viewport.height);
        gl2.bindVertexArray(wire.edgeVao);
        gl.useProgram(wire.edgeProgram); gl.uniformMatrix4fv(wire.edgeMatrix, false, this.viewProjection);
        for (const [dx, dy] of EDGE_PASSES) {
          gl.uniform2f(wire.edgeShift, dx * stepX, dy * stepY);
          for (const [first, count] of this.ranges) gl2.drawElements(gl.LINES, (count / 6) * 4, gl.UNSIGNED_INT, (first / 6) * 4 * 4);
        }
        gl2.bindVertexArray(wire.pointVao);
        gl.useProgram(wire.pointProgram); gl.uniformMatrix4fv(wire.pointMatrix, false, this.viewProjection);
        for (const [first, count] of this.ranges) gl2.drawElements(gl.POINTS, count / 6, gl.UNSIGNED_INT, (first / 6) * 4);
        gl2.bindVertexArray(wire.fillVao);
      }
      drawEnded = performance.now();
    } finally {
      restoreWebGlDrawState(gl, previous);
      this.lastTiming.drawMs = Math.max(0, drawEnded - drawStarted);
      this.lastTiming.stateMs = Math.max(0, performance.now() - started - this.lastTiming.drawMs);
    }
  }

  dispose(): void {
    this.gl.deleteBuffer(this.buffer);
    this.gl.deleteProgram(this.program);
    if (this.wire !== null) {
      const gl2 = this.gl as WebGL2RenderingContext;
      gl2.deleteProgram(this.wire.edgeProgram); gl2.deleteProgram(this.wire.pointProgram);
      for (const vao of [this.wire.fillVao, this.wire.edgeVao, this.wire.pointVao]) gl2.deleteVertexArray(vao);
      gl2.deleteBuffer(this.wire.edgeIndices); gl2.deleteBuffer(this.wire.pointIndices);
      this.wire = null;
    }
    this.ranges = [];
    this.vertexCount = 0; this.arena = null; this.slots.clear();
  }
}

/** Sorted ranges merged where they touch or overlap. */
function coalesce(ranges: Array<[number, number]>): Array<[number, number]> {
  const sorted = ranges.slice().sort((a, b) => a[0] - b[0]);
  const out: Array<[number, number]> = [];
  for (const [from, to] of sorted) {
    const last = out[out.length - 1];
    if (last !== undefined && from <= last[1]) last[1] = Math.max(last[1], to); else out.push([from, to]);
  }
  return out;
}
