import { Canvas, useThree } from '@react-three/fiber';
import { useEffect, useLayoutEffect, useMemo, useRef } from 'react';
import * as THREE from 'three';
import { makeLabelTexture, toThree } from '../../components/SceneViewport';
import { useOrbitControlsOwner, useOwnedOrbitControls, type OrbitControlsRef } from '../../components/useOrbitControls';
import { cableRadius, type rebuildDraft } from '../../domain/geometryDraft';

import { stationText, type classifyLinks } from '../../domain/layoutFeedback';

type Props = ReturnType<typeof rebuildDraft> & {
  links: ReturnType<typeof classifyLinks>;
  pinned: ReadonlySet<number>;
  selected: number;
  locked: boolean;
  top: boolean;
  grid: number;
  remember: () => void;
  move: (id:number,x:number,y:number) => void;
};

function Label({name}:{name:string}) {
  const texture = useMemo(()=>makeLabelTexture(name),[name]);
  useEffect(()=>()=>texture.dispose(),[texture]);
  return <sprite position={[0,0.13,0]} center={[.5,-.2]} scale={[.103,.039,1]} renderOrder={3}>
    <spriteMaterial map={texture} sizeAttenuation={false} transparent depthTest={false}/>
  </sprite>;
}

function Coordinates({text, selected}:{text:string;selected:boolean}) {
  const texture = useMemo(()=> {
    const canvas = document.createElement('canvas');
    canvas.width=384; canvas.height=144;
    const map = new THREE.CanvasTexture(canvas);
    map.colorSpace=THREE.SRGBColorSpace;
    return map;
  },[]);
  const invalidate = useThree(s=>s.invalidate);
  useLayoutEffect(()=>{
    const ctx = (texture.image as HTMLCanvasElement).getContext('2d');
    if (!ctx) return;
    const [id,x,y,z] = text.split('  ');
    ctx.clearRect(0,0,384,144);
    ctx.fillStyle='#10223780'; ctx.fillRect(0,0,384,144);
    ctx.fillStyle=selected?'#ffb55e':'#7cf4db';
    ctx.font='bold 42px monospace'; ctx.fillText(id,12,44);
    ctx.fillStyle='#fff';
    ctx.font='36px monospace'; ctx.fillText(x,110,44); ctx.fillText(y,12,90); ctx.fillText(z,12,132);
    texture.needsUpdate=true;
    invalidate();
  },[text,selected,texture,invalidate]);
  useEffect(()=>()=>texture.dispose(),[texture]);
  return <sprite position={[0,.16,0]} center={[.5,-.08]} scale={[.31,.116,1]} renderOrder={selected?6:4}>
    <spriteMaterial map={texture} sizeAttenuation={false} transparent depthTest={false} depthWrite={false}/>
  </sprite>;
}

function Cable({end,color='#8297aa'}:{end:THREE.Vector3;color?:string}) {
  const length = end.length();
  const q = new THREE.Quaternion().setFromUnitVectors(new THREE.Vector3(0,1,0),end.clone().normalize());
  return <mesh position={end.clone().multiplyScalar(.5)} quaternion={q}>
    <cylinderGeometry args={[.012,.012,length,6]}/><meshBasicMaterial color={color}/>
  </mesh>;
}

function Scene(props: Props & { owner: OrbitControlsRef }) {
  const { camera, gl, invalidate } = useThree();
  const controls = useOwnedOrbitControls(props.owner);
  const { stations, pinned, selected, options, regions, grid, top } = props;
  const active = selected === 0 ? null : stations[selected-1];
  const extent = Math.max(1000,...stations.map(p=>p.cable));
  const factor = 3 / extent;
  const world = (x:number,y:number,z:number) => new THREE.Vector3(...toThree([x*factor,y*factor,z*factor]));
  const radius = active ? cableRadius(active.cable,active.z) : null;
  const uncertain = active && (active.x===null || active.y===null);
  const latest = useRef(props);
  useLayoutEffect(()=>{latest.current=props;});

  useEffect(()=>{
    controls.enablePan = false;
    controls.minDistance = 2;
    controls.maxDistance = 22;
    controls.maxPolarAngle = Math.PI/2 - .06;
    controls.target.set(0,0,0);
    const redraw = () => invalidate();
    controls.addEventListener('change',redraw);
    return ()=>controls.removeEventListener('change',redraw);
  },[controls,invalidate]);
  useEffect(()=>{
    if (top) camera.position.set(0,9,.001);
    else camera.position.set(4,6,6);
    controls.update();
    invalidate();
  },[camera,controls,top,invalidate]);

  useLayoutEffect(()=>{
    // In MAIN view only OrbitControls handles pointers, even over a receiver.
    if (props.locked || selected === 0) return;
    const el = gl.domElement;
    const ray = new THREE.Raycaster();
    let gesture: { pointer:number; hit:number; x:number; y:number; moved:boolean } | undefined;
    const aim = (e:PointerEvent) => {
      const r = el.getBoundingClientRect();
      ray.setFromCamera(new THREE.Vector2(2*(e.clientX-r.left)/r.width-1,1-2*(e.clientY-r.top)/r.height),camera);
    };
    const place = (e:PointerEvent) => {
      aim(e);
      // Ray through the pointer intersects the receiver's constant-height XY plane.
      const h = latest.current.stations[selected-1].z ?? 0;
      const pos = ray.ray.intersectPlane(new THREE.Plane(new THREE.Vector3(0,1,0),-h*factor),new THREE.Vector3());
      if (pos) latest.current.move(selected,Math.round(pos.x/factor),Math.round(-pos.z/factor));
    };
    const down = (e:PointerEvent) => {
      if (gesture) { gesture=undefined; controls.enabled=true; return; }
      if (!e.isPrimary || e.button!==0) return;
      aim(e);
      let hit = -1, nearest = Infinity;
      for (const p of [{id:0,x:0,y:0,z:0},...latest.current.stations]) {
        if (p.x===null || p.y===null) continue;
        const at = new THREE.Vector3(...toThree([p.x*factor,p.y*factor,(p.z??0)*factor]));
        const distance = ray.ray.origin.distanceTo(at);
        if (distance < nearest && ray.ray.distanceToPoint(at) < .21) { nearest=distance; hit=p.id; }
      }
      if (hit>=0 && hit!==selected) return;
      gesture = {pointer:e.pointerId,hit,x:e.clientX,y:e.clientY,moved:false};
      if (hit>=0) { controls.enabled=false; el.setPointerCapture(e.pointerId); }
    };
    const move = (e:PointerEvent) => {
      if (!gesture || gesture.pointer!==e.pointerId) return;
      if (!gesture.moved && Math.hypot(e.clientX-gesture.x,e.clientY-gesture.y)<4) return;
      if (!gesture.moved && gesture.hit>0) latest.current.remember();
      gesture.moved=true;
      if (gesture.hit>0) place(e);
    };
    const end = (e:PointerEvent) => {
      if (!gesture || gesture.pointer!==e.pointerId) return;
      if (e.type==='pointerup' && gesture.hit<0 && !gesture.moved) {
        latest.current.remember();
        place(e);
      }
      gesture=undefined;
      controls.enabled=true;
    };
    const listeners = [['pointerdown',down],['pointermove',move],['pointerup',end],['pointercancel',end],['lostpointercapture',end]] as const;
    for(const [event,fn] of listeners) el.addEventListener(event,fn,true);
    return ()=>{
      controls.enabled=true;
      for(const [event,fn] of listeners) el.removeEventListener(event,fn,true);
    };
  },[camera,controls,gl,factor,props.locked,selected]);

  const cells = Math.ceil(extent/grid);
  return <>
    <ambientLight intensity={1.1}/><directionalLight position={[3,7,2]} intensity={1.8}/>
    <gridHelper args={[2*cells*grid*factor,2*cells,'#7291a0','#547184']}/>
    <group position={[3.25,0,0]}><Label name="X"/></group>
    <group position={[0,0,-3.25]}><Label name="Y"/></group>
    <mesh><boxGeometry args={[.27,.24,.27]}/><meshStandardMaterial color={selected===0?'#ff9237':'#537b99'}/><Label name="MAIN"/></mesh>
    {active && radius!==null && <group position={[0,(active.z??0)*factor,0]}>
      <mesh rotation={[-Math.PI/2,0,0]}>
        <circleGeometry args={[radius*factor,96]}/>
        <meshBasicMaterial color="#18b4a0" transparent opacity={uncertain ? .18 : .06} depthWrite={false}/>
      </mesh>
      <mesh rotation={[-Math.PI/2,0,0]}>
        <ringGeometry args={[Math.max(0,radius*factor-.016),radius*factor,96]}/>
        <meshBasicMaterial color="#18b4a0"/>
      </mesh>
      {uncertain && regions[selected].map((p,i)=><mesh key={i} position={[p.x*factor,.004,-p.y*factor]} rotation={[-Math.PI/2,0,0]}>
        <ringGeometry args={[Math.max(0,p.radius*factor-.016),p.radius*factor,96]}/>
        <meshBasicMaterial color="#ffab46"/>
      </mesh>)}
      {uncertain && options[selected].map((p,i)=><mesh key={'option'+i} position={[p.x*factor,0,-p.y*factor]}>
        <sphereGeometry args={[.145,12,8]}/><meshBasicMaterial wireframe color="#f39339"/>
      </mesh>)}
    </group>}
    {props.links.map(({a,b,problem})=>{
      if (!problem || problem==='missing') return null;
      const left = a===0 ? {x:0,y:0,z:0} : stations[a-1];
      const right = stations[b-1];
      const from = world(left.x!,left.y!,left.z!);
      const diff = world(right.x!,right.y!,right.z!).sub(from);
      const color = problem==='ble' ? '#ffb641' : '#ff415a';
      return <group key={a*10+b} position={from}>
        {problem==='duplicate' ? <mesh><sphereGeometry args={[.24,12,8]}/><meshBasicMaterial color={color} wireframe/></mesh>
          : <Cable end={diff} color={color}/>}
      </group>;
    })}
    {stations.map(p=>{
      if (p.x===null || p.y===null) {
        if (p.id===selected) return null;
        return <group key={p.id}>{options[p.id].map((q,i)=>
          <mesh key={i} position={world(q.x,q.y,p.z??0)}>
            <sphereGeometry args={[.12,10,6]}/>
            <meshBasicMaterial color="#719ba3" wireframe transparent opacity={.6}/>
            <Label name={'G'+p.id+'?'}/>
          </mesh>)}</group>;
      }
      const at = world(p.x,p.y,p.z??0);
      return <group key={p.id}>
        {!props.links.some(l=>l.a===0 && l.b===p.id && l.problem) && <Cable end={at}/>}
        {p.z!==null && p.z!==0 && <mesh position={[at.x,at.y/2,at.z]}>
          <cylinderGeometry args={[.009,.009,Math.abs(at.y),5]}/><meshBasicMaterial color="#ffbd48"/>
        </mesh>}
        <mesh position={at}>
          {pinned.has(p.id)?<boxGeometry args={[.24,.24,.24]}/>:<sphereGeometry args={[.145,18,12]}/>}
          <meshStandardMaterial color={p.id===selected?'#ff9237':'#1ab6a2'} wireframe={p.z===null}/>
          <Coordinates text={stationText(p)} selected={p.id===selected}/>
        </mesh>
      </group>;
    })}
  </>;
}

export default function GeometryViewport(props:Props) {
  const owner = useOrbitControlsOwner();
  return <Canvas dpr={[1,1.5]} frameloop="demand" camera={{position:[4,6,6],fov:48,near:.05,far:64}}>
    <Scene {...props} owner={owner}/>
  </Canvas>;
}
