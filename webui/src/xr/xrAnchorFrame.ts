import { clientDiagnostics } from '../data/clientDiagnostics';
import { RELOCK_ADOPT_MAX_SHIFT_MM, RELOCK_ADOPT_MAX_TURN_RAD } from './fiducial/continuationRelocalization';
import { multiplyMat4, rigidInverse } from './projectionMath';
import { matrixAngularDistance, unitQuaternion, validRigidMatrix } from './xrSpatialPose';

export interface XrAnchorLike {
  anchorSpace: object;
  delete(): void;
}

interface AnchorReferenceSpace {
  getOffsetReferenceSpace?(originOffset: object): AnchorReferenceSpace;
}

interface AnchorFrame {
  createAnchor?(pose: object, space: object): Promise<XrAnchorLike>;
  trackedAnchors?: ReadonlySet<XrAnchorLike>;
  getPose?(space: object, baseSpace: object): { transform: {matrix:ArrayLike<number>};emulatedPosition?:boolean } | null;
}

export function offsetXrSpace<T extends AnchorReferenceSpace>(reference: T, rawFromScan: ArrayLike<number>): T | null {
  const RigidTransform = (globalThis as typeof globalThis & {
    XRRigidTransform?: new (position: {x:number;y:number;z:number}, orientation: {x:number;y:number;z:number;w:number}) => object;
  }).XRRigidTransform;
  if (RigidTransform===undefined||reference.getOffsetReferenceSpace===undefined||!validRigidMatrix(rawFromScan)) return null;
  const {qx,qy,qz,qw}=unitQuaternion(rawFromScan);
  return reference.getOffsetReferenceSpace(new RigidTransform(
    {x:rawFromScan[12],y:rawFromScan[13],z:rawFromScan[14]},{x:qx,y:qy,z:qz,w:qw},
  )) as T;
}

export function spatialOffsetsAgree(a: ArrayLike<number>, b: ArrayLike<number>): boolean {
  return Math.hypot(a[12]-b[12],a[13]-b[13],a[14]-b[14])*1000<=RELOCK_ADOPT_MAX_SHIFT_MM &&
    matrixAngularDistance(a,b)<=RELOCK_ADOPT_MAX_TURN_RAD;
}

/** One nearby anchor for the entire live scan. Its estimate still passes the normal tag veto. */
export class XrAnchorFrame<T extends AnchorReferenceSpace> {
  private anchor: XrAnchorLike | null = null;
  private ticket = 0;
  private attempted = false;
  private anchorFromScan: Float32Array | null=null;
  private lastOffset: Float32Array | null=null;
  private scanSpace: T | null=null;
  private verifiedOffset: Float32Array | null = null;
  private fallbackSpace: T | null = null;

  /** Anchors created up to this ticket belong to a session that has ended: the browser releases them with it. */
  private sessionEndedUpTo = 0;

  /**
   * `sessionEnded`: the XR session is over. XRAnchor.delete() on an anchor of an ended session crashes the Chrome renderer natively (issue #45:
   * the page died inside this call right after `XR_END_EVENT`, a try/catch cannot stop that), so the anchor is only forgotten, never deleted.
   */
  dispose(options: { sessionEnded?: boolean } = {}): void {
    ++this.ticket;
    if(options.sessionEnded===true)this.sessionEndedUpTo=this.ticket;
    if(this.anchor!==null&&options.sessionEnded!==true)this.delete(this.anchor);
    this.anchor=null;
    this.attempted=false;
    this.anchorFromScan=null;
    this.lastOffset=null;
    this.scanSpace=null;
    this.verifiedOffset=null;
    this.fallbackSpace=null;
  }

  restartAt(rawFromScan: Float32Array, space: T): void {
    this.dispose();
    this.verifiedOffset = rawFromScan.slice();
    this.fallbackSpace = space;
  }

  private delete(anchor: XrAnchorLike): void {
    try { anchor.delete(); } catch { /* The XR session may already own teardown. */ }
  }

  private observe(frame: AnchorFrame, reference: T): ArrayLike<number> | null {
    const anchor=this.anchor;
    if(anchor===null)return null;
    const tracked=frame.trackedAnchors;
    if(tracked!==undefined&&!tracked.has(anchor))return null;
    const pose=frame.getPose?.(anchor.anchorSpace,reference);
    return pose==null||pose.emulatedPosition===true||!validRigidMatrix(pose.transform.matrix)?null:pose.transform.matrix;
  }

  candidateOffset(frame: AnchorFrame, reference: T): Float32Array | null {
    if (this.anchorFromScan===null) return null;
    try {
      const rawFromAnchor=this.observe(frame,reference);
      return rawFromAnchor===null?null:multiplyMat4(rawFromAnchor,this.anchorFromScan);
    } catch { return null; }
  }

  /** Null after activation means admission must close; silently reverting to local-floor would mix frames. */
  sample(frame: AnchorFrame, reference: T, cameraPose: object, enabledFeatures?: readonly string[]): T | null {
    const fallback = this.fallbackSpace ?? reference;
    if(!this.attempted){
      this.attempted=true;
      if(frame.createAnchor===undefined||reference.getOffsetReferenceSpace===undefined||
          !('XRRigidTransform' in globalThis)||(enabledFeatures!==undefined&&!enabledFeatures.includes('anchors'))){
        clientDiagnostics.info('XR_ANCHOR_FRAME',{state:'unavailable'});
        return fallback;
      }
      const ticket=this.ticket;
      try{
        void frame.createAnchor(cameraPose,reference).then(anchor=>{
          if(ticket!==this.ticket){if(ticket>=this.sessionEndedUpTo)this.delete(anchor);}
          else this.anchor=anchor;
        },()=>{if(ticket===this.ticket)clientDiagnostics.info('XR_ANCHOR_FRAME',{state:'create-failed'});});
      }catch{clientDiagnostics.info('XR_ANCHOR_FRAME',{state:'create-failed'});}
    }
    if(this.anchor===null)return fallback;
    try{
      const rawFromAnchor=this.observe(frame,reference);
      if(rawFromAnchor===null)return this.anchorFromScan===null?fallback:null;
      if(this.anchorFromScan===null){
        // Bind at the first usable observation so attaching does not move existing data.
        const anchorFromRaw=rigidInverse(rawFromAnchor);
        if(anchorFromRaw===null)return fallback;
        this.anchorFromScan=this.verifiedOffset===null?anchorFromRaw:multiplyMat4(anchorFromRaw,this.verifiedOffset);
        if(this.anchorFromScan===null)return fallback;
        clientDiagnostics.info('XR_ANCHOR_FRAME',{state:'relative',verified:false});
      }
      const offset=multiplyMat4(rawFromAnchor,this.anchorFromScan);
      if(offset===null)return null;
      this.verifiedOffset??=offset;
      if(!spatialOffsetsAgree(this.verifiedOffset,offset)||(this.lastOffset!==null&&!spatialOffsetsAgree(this.lastOffset,offset)))return null;
      if(this.lastOffset!==null&&offset.every((value,index)=>value===this.lastOffset![index]))return this.scanSpace;
      this.scanSpace=offsetXrSpace(reference,offset);
      this.lastOffset=offset;
      return this.scanSpace;
    }catch{return this.anchorFromScan===null?fallback:null;}
  }
}
