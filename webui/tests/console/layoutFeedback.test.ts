import { expect, it } from 'vitest';
import { deriveLayout, type Station } from '../../src/domain/geometryDraft';
import { classifyLinks, stationText } from '../../src/domain/layoutFeedback';

const square: Station[] = [[3000,0],[0,4000],[-3000,0],[0,-4000]].map(([x,y],i)=>({id:i+1,x,y,z:0,cable:5000}));
it('distinguishes failed BLE from manual placement violations in either direction', () => {
  const links = classifyLinks(square,[{node_a:2,node_b:1,state:'retry_exhausted',distance_mm:0}]);
  expect(links.filter(p=>p.problem)).toMatchObject([{a:1,b:2,mm:5000,problem:'ble'}]);
  expect(deriveLayout(square).issue).toBeNull();
  const invalid = square.map(p=>({...p}));
  invalid[0].x=5001;
  invalid[2].x=5000;
  const bad = classifyLinks(invalid,[]);
  expect(bad.filter(p=>p.problem)).toMatchObject([{a:0,b:1,problem:'cable'},{a:1,b:3,problem:'duplicate'}]);
  invalid[0].x=4990;
  expect(classifyLinks(invalid,[]).some(p=>p.problem)).toBe(false);
  invalid[2].z=null;
  expect(classifyLinks(invalid,[]).filter(p=>p.problem==='missing')).toHaveLength(4);
});
it('displays signed coordinates in metres and flags a line of receivers',()=>{
  expect(stationText({...square[0],x:-1456,y:200,z:null})).toBe('G1  X -1.456  Y 0.200  Z ? m');
  const line = square.map((p,i)=>({...p,x:i*1000,y:300}));
  expect(classifyLinks(line,[]).filter(p=>p.problem==='collinear')).toHaveLength(6);
});
