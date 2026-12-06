/* A WebGL context that remembers what the application sent to it: the contents of every buffer (bufferData / bufferSubData), the bytes uploaded, and the
   draw calls. Everything else answers with a harmless default, so the production renderers run unchanged on it. Triangle coordinates are read from the
   mirrored buffer, i.e. from what the GPU would hold, not from what the renderer says it has. */
export interface RecordedDraw { first: number; count: number; bufferId: number; mode?: number; indexed?: boolean }

export class RecordingGl {
  readonly buffers = new Map<number, Uint8Array>();
  readonly draws: RecordedDraw[] = [];
  uploadedBytes = 0;
  uploadCalls = 0;
  bufferDataCalls = 0;
  private nextId = 1;
  private bound: number | null = null;
  private readonly ids = new WeakMap<object, number>();
  private readonly overrides = new Map<string | symbol, unknown>();
  readonly proxy: WebGLRenderingContext;

  constructor() {
    const self = this;
    const constants = new Map<string, number>();
    const target: Record<string | symbol, unknown> = {};
    this.proxy = new Proxy(target, {
      set: (_t, key, value) => { self.overrides.set(key, value); return true; },
      get: (_t, key) => {
        if (self.overrides.has(key)) return self.overrides.get(key);
        if (typeof key === 'symbol') return undefined;
        if (key in impl) return (impl as Record<string, unknown>)[key];
        if (/^[A-Z][A-Z0-9_]*$/.test(key)) { if (!constants.has(key)) constants.set(key, 0x8000 + constants.size); return constants.get(key); }
        if (key === 'canvas') return undefined;
        return () => null;
      },
    }) as unknown as WebGLRenderingContext;
    const idOf = (o: object): number => this.ids.get(o)!;
    const impl = {
      createBuffer: () => { const o = {}; const id = this.nextId++; this.ids.set(o, id); return o; },
      createShader: () => ({}), createProgram: () => ({}), getShaderParameter: () => true, getProgramParameter: () => true,
      getAttribLocation: () => 0, getUniformLocation: () => ({}),
      getParameter: () => null, isEnabled: () => false, getVertexAttrib: () => 0, getVertexAttribOffset: () => 0,
      bindBuffer: (_target: number, buffer: object | null) => { this.bound = buffer === null ? null : idOf(buffer); },
      bufferData: (_target: number, data: number | ArrayBufferView, _usage: number) => {
        this.bufferDataCalls += 1;
        const size = typeof data === 'number' ? data : data.byteLength;
        const bytes = new Uint8Array(size);
        if (typeof data !== 'number') bytes.set(new Uint8Array(data.buffer, data.byteOffset, data.byteLength));
        this.buffers.set(this.bound!, bytes);
        this.uploadedBytes += typeof data === 'number' ? 0 : size;
      },
      bufferSubData: (_target: number, offset: number, data: ArrayBufferView) => {
        this.uploadCalls += 1; this.uploadedBytes += data.byteLength;
        this.buffers.get(this.bound!)!.set(new Uint8Array(data.buffer, data.byteOffset, data.byteLength), offset);
      },
      deleteBuffer: (buffer: object) => { this.buffers.delete(idOf(buffer)); },
      drawArrays: (mode: number, first: number, count: number) => { this.draws.push({ first, count, bufferId: this.bound ?? -1, mode }); },
      drawElements: (mode: number, count: number, _type: number, offset: number) => { this.draws.push({ first: offset, count, bufferId: this.bound ?? -1, mode, indexed: true }); },
    };
  }

  /** The floats of the (single) vertex buffer, as the GPU holds them. */
  floats(): Float32Array {
    const [bytes] = [...this.buffers.values()];
    return bytes === undefined ? new Float32Array(0) : new Float32Array(bytes.buffer, bytes.byteOffset, Math.floor(bytes.byteLength / 4));
  }
}
