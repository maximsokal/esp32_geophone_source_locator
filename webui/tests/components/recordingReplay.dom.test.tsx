import { fireEvent, screen, waitFor } from '@testing-library/react';
import { afterEach, expect, it, vi } from 'vitest';
import RecordingReplay from '../../src/features/seismic/RecordingReplay';
import DownloadRecording from '../../src/features/seismic/DownloadRecording';
import { envelopePolylinePoints } from '../../src/features/seismic/savedWaveform';
import { renderUi } from './setup';

const api = vi.hoisted(() => ({
  downloadSessionSamples: vi.fn(), fetchSessionExportMeta: vi.fn(), getCalcSettings: vi.fn(),
  uploadPhoneCalculation: vi.fn(), runKernelInWorker: vi.fn(),
}));
vi.mock('../../src/api/deviceApi', () => api);
vi.mock('../../src/wasm/kernelClient', () => api);
afterEach(() => { vi.restoreAllMocks(); vi.unstubAllGlobals(); vi.clearAllMocks(); });
const props = {objectId:'OBJ_0002', sessionId:'S000009', frames:6, rate:200000};

it('offers exact binary download with a session-specific name', async () => {
  const click = vi.spyOn(HTMLAnchorElement.prototype,'click').mockImplementation(()=>{});
  const url = vi.fn((_blob: Blob)=>'blob:recording');
  vi.stubGlobal('URL', {createObjectURL:url,revokeObjectURL:vi.fn()});
  api.downloadSessionSamples.mockResolvedValue(new ArrayBuffer(45));
  renderUi(<DownloadRecording {...props}/>);
  fireEvent.click(screen.getByRole('button',{name:/Download recording/}));
  await waitFor(()=>expect(click).toHaveBeenCalledOnce());
  expect(click.mock.instances[0]).toHaveProperty('download','OBJ_0002-S000009-samples.bin');
  expect(url.mock.calls[0]?.[0]).toHaveProperty('size',45);
});

it('plays G4 and sends only selected original frames to the local solver without uploading',async()=>{
  const bytes = new ArrayBuffer(24+6*24);
  new Uint8Array(bytes).set(new TextEncoder().encode('GEOSEIS1'));
  const view=new DataView(bytes);
  view.setUint16(8,1,true);view.setUint16(10,4,true);view.setUint32(12,200000,true);
  for(let i=0;i<6;i++) {
    view.setBigInt64(24+i*24,BigInt(i*5),true);
    view.setFloat32(44+i*24,i+1,true);
  }
  api.downloadSessionSamples.mockResolvedValue(bytes);
  api.fetchSessionExportMeta.mockResolvedValue({frames:6,sampleRateHz:200000,geometry:{}});
  api.getCalcSettings.mockResolvedValue({settings:{minimum_snr:3}});
  api.runKernelInWorker.mockResolvedValue({status:0,runs:[{method_name:'tdoa',solved:true,source_position:{x_m:1,y_m:2,z_m:3}}]});
  const start=vi.fn(),close=vi.fn(),samples=new Float32Array(3);
  vi.stubGlobal('AudioContext',class {
    currentTime=0;sampleRate=200000;resume=async()=>{};close=close;
    createBuffer(){return {getChannelData:()=>samples};}
    createBufferSource(){return {start,connect:vi.fn()};}
  });
  renderUi(<RecordingReplay {...props}/>);
  fireEvent.click(screen.getByRole('button',{name:/Load full/}));
  fireEvent.click(await screen.findByRole('button',{name:'G4'}));
  const [first,end]=screen.getAllByRole('spinbutton');
  fireEvent.change(first,{target:{value:'2'}});
  fireEvent.change(end,{target:{value:'5'}});
  fireEvent.click(screen.getByRole('button',{name:/Play G4/}));
  await waitFor(()=>expect(start).toHaveBeenCalledOnce());
  expect(samples[0]).toBeCloseTo(0.15);
  fireEvent.click(screen.getByRole('button',{name:/Stop G4/}));
  fireEvent.click(screen.getByRole('button',{name:/Locate source/}));
  expect(await screen.findByText(/1, 2, 3 m/)).toBeTruthy();
  const data=api.runKernelInWorker.mock.calls[0][0].recording;
  expect(data.sourceIndices).toEqual([2,3,4]);
  expect(Array.from(data.channelUv)).toEqual([0,0,0,3,0,0,0,4,0,0,0,5]);
  expect(api.uploadPhoneCalculation).not.toHaveBeenCalled();
});

it('expands a DC-offset envelope while preserving original values',()=>{
  const channel={id:4,min_uv:-83470,max_uv:-68360};
  const points=[{timestamp_us:0,end_timestamp_us:1,channels:[channel,channel,channel,channel]}];
  const line=envelopePolylinePoints(points,3,720,120,0,1,undefined,false,true);
  expect(line.min).toContain('105.9');
  expect(line.max).toContain('14.1');
  expect(channel.min_uv).toBe(-83470);
});
