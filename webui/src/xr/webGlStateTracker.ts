/**
 * The state of a WebGL context as the application set it, so that saving and restoring around a pass needs no gl.getParameter / isEnabled /
 * getVertexAttrib: those wait for the GPU process, and MDN lists them as blocking calls to avoid in a frame loop. The idea is that of three.js
 * WebGLState; here the cache watches the context itself: every state-changing method of THIS context object is wrapped, so a change by any module is
 * seen and none has to be told to go through the cache.
 *
 * A value is asked from the context once, the first time it is needed before anything set it. What the cache cannot see is handled explicitly: deleting a
 * bound object unbinds it, and a lost or restored context forgets everything (`invalidate`).
 */
export interface VertexAttribState {
  enabled: boolean;
  buffer: WebGLBuffer | null;
  size: number;
  type: number;
  normalized: boolean;
  stride: number;
  offset: number;
  divisor: number | null;
}

type Gl = WebGLRenderingContext | WebGL2RenderingContext;
type Method = (...args: never[]) => unknown;

const trackers = new WeakMap<object, WebGlStateTracker>();

export class WebGlStateTracker {
  private readonly values = new Map<string, unknown>();
  /* per vertex array (null: the default one), per location */
  private readonly attributes = new Map<object | null, Map<number, VertexAttribState>>();

  private constructor(private readonly gl: Gl) {
    this.watch();
    const canvas = (gl as { canvas?: { addEventListener?: (type: string, listener: () => void) => void } }).canvas;
    canvas?.addEventListener?.('webglcontextlost', () => this.invalidate());
    canvas?.addEventListener?.('webglcontextrestored', () => this.invalidate());
  }

  /** The tracker of this context; the first call starts watching it. */
  static of(gl: Gl): WebGlStateTracker {
    let tracker = trackers.get(gl);
    if (tracker === undefined) {
      tracker = new WebGlStateTracker(gl);
      trackers.set(gl, tracker);
    }
    return tracker;
  }

  /** Forget everything: what is needed next is asked from the context again. */
  invalidate(): void {
    this.values.clear();
    this.attributes.clear();
  }

  private cached<T>(name: string, ask: () => T): T {
    if (!this.values.has(name)) this.values.set(name, ask());
    return this.values.get(name) as T;
  }

  private parameter<T>(name: string, parameter: number): T {
    return this.cached(name, () => this.gl.getParameter(parameter) as T);
  }

  private get gl2(): WebGL2RenderingContext | null {
    const gl = this.gl as WebGL2RenderingContext;
    return typeof gl.bindVertexArray === 'function' && typeof gl.READ_FRAMEBUFFER_BINDING === 'number' ? gl : null;
  }

  get activeTexture(): number { return Number(this.parameter('activeTexture', this.gl.ACTIVE_TEXTURE)); }

  /** The TEXTURE_2D bound to a texture unit (given as gl.TEXTURE0 + n). */
  texture2D(unit: number): WebGLTexture | null {
    return this.cached(`texture:${unit}`, () => {
      const active = this.activeTexture;
      if (unit !== active) this.gl.activeTexture(unit);
      const bound = this.gl.getParameter(this.gl.TEXTURE_BINDING_2D) as WebGLTexture | null;
      if (unit !== active) this.gl.activeTexture(active);
      return bound;
    });
  }

  get program(): WebGLProgram | null { return this.parameter('program', this.gl.CURRENT_PROGRAM); }
  get arrayBuffer(): WebGLBuffer | null { return this.parameter('arrayBuffer', this.gl.ARRAY_BUFFER_BINDING); }
  /* exists wherever the context has the binding point (WebGL1 has none) */
  get pixelPackBuffer(): WebGLBuffer | null {
    const binding = (this.gl as WebGL2RenderingContext).PIXEL_PACK_BUFFER_BINDING;
    return typeof binding === 'number' ? this.parameter('pixelPackBuffer', binding) : null;
  }
  get vertexArray(): WebGLVertexArrayObject | null { const gl2 = this.gl2; return gl2 === null ? null : this.parameter('vertexArray', gl2.VERTEX_ARRAY_BINDING); }
  get framebuffer(): WebGLFramebuffer | null { return this.parameter('drawFramebuffer', this.gl.FRAMEBUFFER_BINDING); }
  get drawFramebuffer(): WebGLFramebuffer | null { const gl2 = this.gl2; return gl2 === null ? null : this.parameter('drawFramebuffer', gl2.DRAW_FRAMEBUFFER_BINDING); }
  get readFramebuffer(): WebGLFramebuffer | null { const gl2 = this.gl2; return gl2 === null ? null : this.parameter('readFramebuffer', gl2.READ_FRAMEBUFFER_BINDING); }

  /** A copy: the caller may keep it while the viewport moves on. */
  get viewport(): Int32Array {
    return new Int32Array(this.cached('viewport', () => {
      const value = this.gl.getParameter(this.gl.VIEWPORT) as ArrayLike<number> | null;
      return Int32Array.of(Number(value?.[0] ?? 0), Number(value?.[1] ?? 0), Number(value?.[2] ?? 1), Number(value?.[3] ?? 1));
    }));
  }

  capability(capability: number): boolean { return this.cached(`cap:${capability}`, () => this.gl.isEnabled(capability)); }
  get depthMask(): boolean { return this.cached('depthMask', () => Boolean(this.gl.getParameter(this.gl.DEPTH_WRITEMASK))); }
  get depthFunc(): number { return Number(this.parameter('depthFunc', this.gl.DEPTH_FUNC)); }

  get colorMask(): readonly [boolean, boolean, boolean, boolean] {
    return this.cached('colorMask', () => {
      const mask = this.gl.getParameter(this.gl.COLOR_WRITEMASK) as ArrayLike<boolean> | null;
      return [Boolean(mask?.[0] ?? true), Boolean(mask?.[1] ?? true), Boolean(mask?.[2] ?? true), Boolean(mask?.[3] ?? true)] as const;
    });
  }

  get blend(): { srcRgb: number; dstRgb: number; srcAlpha: number; dstAlpha: number; equationRgb: number; equationAlpha: number } {
    const gl = this.gl;
    return {
      srcRgb: Number(this.parameter('blendSrcRgb', gl.BLEND_SRC_RGB)), dstRgb: Number(this.parameter('blendDstRgb', gl.BLEND_DST_RGB)),
      srcAlpha: Number(this.parameter('blendSrcAlpha', gl.BLEND_SRC_ALPHA)), dstAlpha: Number(this.parameter('blendDstAlpha', gl.BLEND_DST_ALPHA)),
      equationRgb: Number(this.parameter('blendEquationRgb', gl.BLEND_EQUATION_RGB)), equationAlpha: Number(this.parameter('blendEquationAlpha', gl.BLEND_EQUATION_ALPHA)),
    };
  }

  /** Attribute `location` of the vertex array that is bound now (a copy). */
  attribute(location: number): VertexAttribState {
    return { ...this.attributeEntry(location) };
  }

  private attributeEntry(location: number): VertexAttribState {
    const array = this.vertexArray;
    let byLocation = this.attributes.get(array);
    if (byLocation === undefined) { byLocation = new Map(); this.attributes.set(array, byLocation); }
    let entry = byLocation.get(location);
    if (entry === undefined) {
      const gl = this.gl;
      entry = {
        enabled: Boolean(gl.getVertexAttrib(location, gl.VERTEX_ATTRIB_ARRAY_ENABLED)),
        buffer: gl.getVertexAttrib(location, gl.VERTEX_ATTRIB_ARRAY_BUFFER_BINDING) as WebGLBuffer | null,
        size: Number(gl.getVertexAttrib(location, gl.VERTEX_ATTRIB_ARRAY_SIZE)),
        type: Number(gl.getVertexAttrib(location, gl.VERTEX_ATTRIB_ARRAY_TYPE)),
        normalized: Boolean(gl.getVertexAttrib(location, gl.VERTEX_ATTRIB_ARRAY_NORMALIZED)),
        stride: Number(gl.getVertexAttrib(location, gl.VERTEX_ATTRIB_ARRAY_STRIDE)),
        offset: Number(gl.getVertexAttribOffset(location, gl.VERTEX_ATTRIB_ARRAY_POINTER)),
        divisor: null,
      };
      byLocation.set(location, entry);
    }
    return entry;
  }

  /* ---- watching ---------------------------------------------------------------------------------------------------------------------------------- */

  private watch(): void {
    const gl = this.gl as unknown as Record<string, unknown>;
    /* `before` sees the arguments while the old state still holds (needed where an entry must be read first); `after` records what the call did */
    const wrap = (name: string, after: (...args: never[]) => void, before?: (...args: never[]) => void): void => {
      const original = gl[name] as Method | undefined;
      if (typeof original !== 'function') return;
      gl[name] = (...args: never[]): unknown => {
        before?.(...args);
        const result = original.apply(this.gl, args);
        after(...args);
        return result;
      };
    };
    const set = (name: string, value: unknown): void => { this.values.set(name, value); };
    const context = this.gl as WebGL2RenderingContext;

    wrap('enable', (capability: never) => set(`cap:${capability}`, true));
    wrap('disable', (capability: never) => set(`cap:${capability}`, false));
    wrap('depthMask', (value: never) => set('depthMask', Boolean(value)));
    wrap('depthFunc', (value: never) => set('depthFunc', value));
    wrap('colorMask', (r: never, g: never, b: never, a: never) => set('colorMask', [Boolean(r), Boolean(g), Boolean(b), Boolean(a)]));
    const blendFactors = (srcRgb: number, dstRgb: number, srcAlpha: number, dstAlpha: number): void => {
      set('blendSrcRgb', srcRgb); set('blendDstRgb', dstRgb); set('blendSrcAlpha', srcAlpha); set('blendDstAlpha', dstAlpha);
    };
    wrap('blendFunc', (src: never, dst: never) => blendFactors(src, dst, src, dst));
    wrap('blendFuncSeparate', (a: never, b: never, c: never, d: never) => blendFactors(a, b, c, d));
    wrap('blendEquation', (equation: never) => { set('blendEquationRgb', equation); set('blendEquationAlpha', equation); });
    wrap('blendEquationSeparate', (rgb: never, alpha: never) => { set('blendEquationRgb', rgb); set('blendEquationAlpha', alpha); });
    wrap('viewport', (x: never, y: never, width: never, height: never) => set('viewport', Int32Array.of(x, y, width, height)));
    wrap('useProgram', (program: never) => set('program', program));
    wrap('activeTexture', (unit: never) => set('activeTexture', unit));
    wrap('bindTexture', (target: never, texture: never) => { if (target === context.TEXTURE_2D) set(`texture:${this.activeTexture}`, texture); });
    wrap('bindBuffer', (target: never, buffer: never) => {
      if (target === context.ARRAY_BUFFER) set('arrayBuffer', buffer);
      else if (target === context.PIXEL_PACK_BUFFER) set('pixelPackBuffer', buffer);
    });
    wrap('bindFramebuffer', (target: never, framebuffer: never) => {
      const both = target !== context.READ_FRAMEBUFFER && target !== context.DRAW_FRAMEBUFFER;
      if (both || target === context.DRAW_FRAMEBUFFER) set('drawFramebuffer', framebuffer);
      if (both || target === context.READ_FRAMEBUFFER) set('readFramebuffer', framebuffer);
    });
    wrap('bindVertexArray', (array: never) => set('vertexArray', array));

    wrap('enableVertexAttribArray', (location: never) => { this.attributeEntry(location).enabled = true; }, (location: never) => { this.attributeEntry(location); });
    wrap('disableVertexAttribArray', (location: never) => { this.attributeEntry(location).enabled = false; }, (location: never) => { this.attributeEntry(location); });
    wrap('vertexAttribPointer', (location: never, size: never, type: never, normalized: never, stride: never, offset: never) => {
      Object.assign(this.attributeEntry(location), { buffer: this.arrayBuffer, size, type, normalized: Boolean(normalized), stride, offset });
    }, (location: never) => { this.attributeEntry(location); void this.arrayBuffer; });

    /* deleting a bound object unbinds it (and detaches a buffer from the attributes of the bound vertex array) */
    const unbind = (object: unknown, ...names: string[]): void => {
      for (const name of names) if (this.values.get(name) === object) this.values.set(name, null);
    };
    wrap('deleteBuffer', (buffer: never) => {
      if (buffer === null) return;
      unbind(buffer, 'arrayBuffer', 'pixelPackBuffer');
      for (const entry of this.attributes.get((this.values.get('vertexArray') as object | undefined) ?? null)?.values() ?? []) if (entry.buffer === buffer) entry.buffer = null;
    });
    wrap('deleteTexture', (texture: never) => {
      if (texture === null) return;
      for (const [name, value] of this.values) if (name.startsWith('texture:') && value === texture) this.values.set(name, null);
    });
    wrap('deleteFramebuffer', (framebuffer: never) => { if (framebuffer !== null) unbind(framebuffer, 'drawFramebuffer', 'readFramebuffer'); });
    wrap('deleteVertexArray', (array: never) => { if (array !== null) { unbind(array, 'vertexArray'); this.attributes.delete(array); } });
    /* a deleted program stays current until another is used, but it cannot be made current again: restoring it would be an error */
    wrap('deleteProgram', (program: never) => { if (program !== null) unbind(program, 'program'); });
  }
}
