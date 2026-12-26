import PlanarSourceNotice, { kernelPicks } from '../objects/PlanarSourceNotice';
import { primaryCandidate, primaryResult } from '../../domain/currentLocalization';
import { useEffect, useMemo, useRef, useState } from 'react';
import { downloadSessionSamples, fetchSessionExportMeta, getCalcSettings, type LocalizationRun } from '../../api/deviceApi';
import { useT } from '../../i18n';
import type { KernelRecording } from '../../wasm/localizationKernel';

import { recordingRange, trace } from './recordingRange';

type Props = {objectId: string; sessionId: string; frames: number; rate: number};

export default function RecordingReplay({objectId, sessionId, frames, rate}: Props) {
  const t = useT();
  const [record,setRecord] = useState<KernelRecording>();
  const [start,setStart] = useState(0);
  const [end,setEnd] = useState(frames);
  const [channel,setChannel] = useState(0);
  const [cursor,setCursor] = useState<number>();
  const [busy,setBusy] = useState(false);
  const [error,setError] = useState('');
  const [attempt,setResults] = useState<{ runs: LocalizationRun[]; picks: unknown }>();
  const results = attempt?.runs;
  const primary = results && primaryResult(results);
  const audio = useRef<AudioContext | null>(null);
  const token = useRef(0);
  const paths = useMemo(() => record ? [0,1,2,3].map(ch => trace(record,ch)) : [], [record]);
  useEffect(() => () => { token.current++; void audio.current?.close(); audio.current = null; }, []);
  const valid = Number.isSafeInteger(start) && Number.isSafeInteger(end) && start >= 0 && end <= frames && start < end;
  function stop() {
    void audio.current?.close();
    audio.current = null;
    setCursor(undefined);
  }
  function select(first: number, last: number) {
    stop();
    setStart(first);
    setEnd(last);
    setResults(undefined);
    setError('');
  }
  async function perform() {
    const id = ++token.current;
    stop();
    setBusy(true);
    setError('');
    setResults(undefined);
    try {
      if (!record) {
        const {parseSamplesFile} = await import('../../wasm/phoneCalculation');
        if (id !== token.current) return;
        const bytes = await downloadSessionSamples(objectId,sessionId);
        if (id !== token.current) return;
        const data = parseSamplesFile(bytes);
        if (data.gapBefore.length !== frames || data.sampleRateHz !== rate) throw Error(t('seismic.record_mismatch'));
        if (id === token.current) setRecord(data);
        return;
      }
      const meta = await fetchSessionExportMeta(objectId,sessionId);
      if (meta.frames !== frames || meta.sampleRateHz !== rate) throw Error(t('seismic.record_mismatch'));
      const {settings} = await getCalcSettings(objectId);
      if (!settings) throw Error(t('seismic.settings_missing'));
      const {runKernelInWorker} = await import('../../wasm/kernelClient');
      if (id !== token.current) return;
      const result = await runKernelInWorker({
        objectId, sessionId, recording: recordingRange(record,start,end),
        configJson: JSON.stringify(settings), geometryJson: JSON.stringify(meta.geometry), computedAtMs: Date.now(),
      });
      if (result.status !== 0) throw Error(result.phase+' ('+result.status+')');
      if (id === token.current) setResults({ runs: result.runs as LocalizationRun[], picks: result.picks });
    } catch (e) {
      if (id === token.current) setError(String(e));
    } finally {
      if (id === token.current) setBusy(false);
    }
  }
  async function play() {
    if (!record || !valid) return;
    if (audio.current) { stop(); return; }
    setError('');
    try {
      const ctx = new AudioContext();
      audio.current = ctx;
      await ctx.resume();
      if (audio.current !== ctx) return;
      const buffer = ctx.createBuffer(1,Math.ceil((end-start)*ctx.sampleRate/rate),ctx.sampleRate);
      const samples = buffer.getChannelData(0);
      // Audio preview only. Never resample the recording passed to the solver.
      let peak = 0;
      for (let i=0; i<samples.length; i++) {
        const a = Math.floor(i*rate/ctx.sampleRate)+start;
        const b = Math.min(end,Math.max(a+1,Math.floor((i+1)*rate/ctx.sampleRate)+start));
        let value = 0;
        for (let j=a; j<b; j++) value += record.channelUv[j*4+channel];
        samples[i] = value/(b-a);
        peak = Math.max(peak,Math.abs(samples[i]));
      }
      if (peak) for (let i=0; i<samples.length; i++) samples[i] *= 0.25/peak;
      const source = ctx.createBufferSource();
      source.buffer = buffer;
      source.connect(ctx.destination);
      source.onended = () => { if (audio.current === ctx) stop(); };
      const begin = ctx.currentTime;
      source.start(begin);
      function tick() {
        if (audio.current !== ctx) return;
        setCursor(Math.min(end,start+Math.floor((ctx.currentTime-begin)*rate)));
        requestAnimationFrame(tick);
      }
      tick();
    } catch (e) { stop(); setError(String(e)); }
  }
  return <section>
    {!record && <button type="button" disabled={busy} onClick={() => void perform()}>{t('seismic.load_replay')}</button>}
    {busy && <span role="status">{t('seismic.loading')}</span>}
    {error && <p role="alert">{error}</p>}
    {record && <>
      <small>{t('seismic.local_preview')}</small>
      {paths.map((path,ch) => <div key={ch} style={{display:'flex',alignItems:'center'}}>
        <button type="button" aria-pressed={channel === ch} onClick={() => {stop();setChannel(ch);}}>G{ch+1}</button>
        <svg style={{flex:1,minWidth:0,height:44}} viewBox="0 0 800 48" preserveAspectRatio="none">
          {valid && <rect x={800*start/frames} width={800*(end-start)/frames} height="48" fill="#46d9d920"/>}
          <path d={path} stroke={channel === ch ? '#5be6dd' : '#829bb7'}/>
          {cursor !== undefined && <path d={'M'+800*cursor/frames+' 0v48'} stroke="#ffd36b" strokeWidth="3"/>}
        </svg>
      </div>)}
      <fieldset disabled={busy} style={{minWidth:0}}>
        {(['start','end'] as const).map((key,i) => <div key={key}>
          <label>
          {t(key==='start'?'seismic.first_frame':'seismic.end_frame')}
          <input type="number" min={0} max={frames} value={i?end:start}
            onChange={e=>i?select(start,Number(e.target.value)):select(Number(e.target.value),end)}/>
          </label>
          <input aria-label={t(key==='start'?'seismic.first_frame':'seismic.end_frame')} style={{width:'100%'}} type="range" min={0} max={frames} value={i?end:start}
            onChange={e=>i?select(start,Number(e.target.value)):select(Number(e.target.value),end)}/>
        </div>)}
        <div className="console-actions">
          <output>{(start/rate).toFixed(4)} – {(end/rate).toFixed(4)} s</output>
          <button type="button" disabled={!valid} onClick={()=>void play()}>{t(cursor===undefined?'seismic.play':'seismic.stop')} G{channel+1}</button>
          <button type="button" disabled={!valid} onClick={()=>void perform()}>{t('seismic.solve_range')}</button>
        </div>
      </fieldset>
      {results && !primary && <p role="status">{t('seismic.no_solution')}</p>}
      {results && <PlanarSourceNotice run={primary} picks={kernelPicks(attempt?.picks)} />}
      {results?.map(r=><div key={r.method_name}>{r.method_name} · {r.uncertainty_too_high || (r.solved && !primaryCandidate(r)) ? t('seismic.unreliable') : r.solved && r.source_position
        ? r.dimensionality === 'planar_2d'
          ? t('overlay.planar_xy', { x: String(r.source_position.x_m), y: String(r.source_position.y_m) })
          : [r.source_position.x_m,r.source_position.y_m,r.source_position.z_m].join(', ')+' m'
        : r.rejection_reason || '—'}</div>)}
    </>}
  </section>;
}
