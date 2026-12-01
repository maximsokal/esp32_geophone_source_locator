import type { StoredSpatialFragment, UnverifiedSpatialFragment } from './continuationDraft';
import type { ContinuationClient } from './continuationClient';
import type { ScanPointCloudSnapshot } from './webxrRuntime';
import { contradictsRelock, relockPairs, withinRelockBounds } from './fiducial/continuationRelocalization';
import { evaluateSpatialRelocalization, spatialFusionFromBase } from './fiducial/spatialRelocalization';
import { rotationMatrix } from './fiducial/tagOrientation';
import { multiplyMat4 } from './projectionMath';
import { decodeScanArtifact, encodeScanArtifact, MAX_SCAN_ARTIFACT_BYTES } from './scanArtifact';
import type { RigidTransform } from './scanContinuation';
import { validRigidMatrix } from './xrSpatialPose';

const identity = Array.from(rotationMatrix([1,0,0,0,1,0,0,0,1]));

function fragmentMembers(fragment: StoredSpatialFragment): NonNullable<UnverifiedSpatialFragment['members']> | null {
  if (fragment.reason !== 'independent' && fragment.reason !== 'compatible-merge') return null;
  const tags = fragment.tags;
  if (!Array.isArray(tags) || tags.length < 3 || tags.length > 5 || new Set(tags.map(tag => tag?.tagId)).size !== tags.length ||
      tags.some(tag => !Number.isInteger(tag?.tagId) || tag.tagId < 0 || tag.tagId > 4 ||
        !Array.isArray(tag.positionMm) || tag.positionMm.length !== 3 || !tag.positionMm.every(Number.isFinite) ||
        !Number.isFinite(tag.uncertaintyMm) || tag.uncertaintyMm < 0 ||
        (tag.rotationScan !== undefined && (!Array.isArray(tag.rotationScan) || !validRigidMatrix(rotationMatrix(tag.rotationScan)))))) return null;
  if (fragment.reason !== 'compatible-merge') {
    const sourceId = fragment.segmentId ?? fragment.id;
    return typeof sourceId === 'string' && sourceId.length > 0 ? [{ sourceId, rootFromSource: identity }] : null;
  }
  const members = fragment.members;
  if (!Array.isArray(members) || members.length < 2 || members.some(member => typeof member?.sourceId !== 'string' ||
      !member.sourceId || !Array.isArray(member.rootFromSource) || !validRigidMatrix(member.rootFromSource)) ||
      new Set(members.map(member => member.sourceId)).size !== members.length) return null;
  return members;
}

export function findSpatialFragmentPair(fragments: readonly StoredSpatialFragment[]): [StoredSpatialFragment, StoredSpatialFragment] | null {
  const entries = fragments.flatMap(fragment => {
    const members = fragmentMembers(fragment);
    return members === null ? [] : [{ fragment, ids: members.map(member => member.sourceId) }];
  });
  for (const [index, a] of entries.entries()) for (const b of entries.slice(index + 1)) {
    const combined = new Set([...a.ids, ...b.ids]);
    if (combined.size !== a.ids.length + b.ids.length) continue;
    if (!entries.some(saved => saved.ids.length === combined.size && saved.ids.every(id => combined.has(id))))
      return [b.fragment, a.fragment];
  }
  return null;
}

/** Derive a local third artifact after the production overlap and tag checks. */
export async function mergeSpatialFragments(
  base:StoredSpatialFragment,extension:StoredSpatialFragment,client:Pick<ContinuationClient,'continue'>,
):Promise<UnverifiedSpatialFragment|null>{
  const baseMembers=fragmentMembers(base), extensionMembers=fragmentMembers(extension);
  if(base.tags===undefined||extension.tags===undefined||baseMembers===null||extensionMembers===null||
      baseMembers.some(member=>extensionMembers.some(other=>other.sourceId===member.sourceId)))return null;
  const inputs=await decodeFragments(base,extension);
  if(inputs===null)return null;
  const observations=spatialFusionFromBase(extension.tags);
  const {fit}=evaluateSpatialRelocalization(base.tags,observations);
  if(fit===null)return null;
  const m=fit.scanFromObserved;
  const tilted=fit.mode==='se3';
  const seed=tilted?{yaw:0,tx:0,ty:0,tz:0}:{yaw:Math.atan2(m[8],m[0]),tx:m[12],ty:-m[14],tz:m[13]};
  const useSurfaces=tilted||base.surfaceOnly===true||extension.surfaceOnly===true||!preservesGrids(inputs[0],seed);
  const pairs=relockPairs(base.tags,observations).filter(pair=>fit.support.includes(pair.tagId)).map(pair=>
    tilted?{...pair,b:mapProjectVector(m,pair.b,1000)}:pair);
  const baseSnapshot=useSurfaces?measuredSurface(inputs[0]):inputs[0];
  const extensionSnapshot=useSurfaces?measuredSurface(inputs[1]):inputs[1];
  const merged=await client.continue(baseSnapshot,tilted?transformSurface(extensionSnapshot,m):extensionSnapshot,{seed,tagCorrespondences:pairs});
  if(!merged.ok||!withinRelockBounds(seed,merged.extensionToBase)||contradictsRelock(merged.extensionToBase,pairs))return null;
  const surfaceOnly=useSurfaces||!preservesGrids(inputs[0],merged.extensionToBase);
  const {yaw,tx,ty,tz}=merged.extensionToBase,c=Math.cos(yaw),s=Math.sin(yaw);
  const refinement=rotationMatrix([c,0,s,0,1,0,-s,0,c],[tx,tz,-ty]);
  const rootFromExtension=tilted?multiplyMat4(refinement,m):refinement;
  if(rootFromExtension===null)return null;
  const members=[...baseMembers];
  for(const member of extensionMembers){
    const rootFromSource=multiplyMat4(rootFromExtension,member.rootFromSource);
    if(rootFromSource===null||!validRigidMatrix(rootFromSource))return null;
    members.push({sourceId:member.sourceId,rootFromSource:Array.from(rootFromSource)});
  }
  return {id:crypto.randomUUID(),epoch:base.epoch,bytes:encodeScanArtifact(surfaceOnly?measuredSurface(merged.snapshot):merged.snapshot),
    reason:'compatible-merge',capturedAtMs:Date.now(),tags:base.tags,members,...(surfaceOnly?{surfaceOnly:true as const}:{}),
    alignment:{matrix:Array.from(rootFromExtension),
      rmsMm:fit.rmsMm,support:fit.support,mode:fit.mode,against:base.id,from:extension.id}};
}

/** A signed axis permutation and integral shifts preserve lattice cells without interpolation. */
function preservesGrids(snapshot: ScanPointCloudSnapshot, {yaw,tx,ty,tz}: RigidTransform): boolean {
  const quarterTurn=yaw/(Math.PI/2);
  if (Math.abs(quarterTurn-Math.round(quarterTurn))>1e-6) return false;
  const spacings=[snapshot.voxelSizeMeters,snapshot.occupancyFineVoxelSizeMeters??snapshot.occupancyVoxelSizeMeters];
  return spacings.every(spacing=>spacing>0&&[tx,ty,tz].every(value=>
    Math.abs(value-Math.round(value/spacing)*spacing)<=1e-6));
}

/** Convert Z-up project coordinates through the Y-up WebXR transform and back. */
function mapProjectVector(m: Float32Array, [x,y,z]: readonly [number,number,number], translationScale: number): [number,number,number] {
  return [m[0]*x-m[8]*y+m[4]*z+m[12]*translationScale,
    -m[2]*x+m[10]*y-m[6]*z-m[14]*translationScale,
    m[1]*x-m[9]*y+m[5]*z+m[13]*translationScale];
}

function transformSurface(snapshot: ScanPointCloudSnapshot, matrix: Float32Array): ScanPointCloudSnapshot {
  const transform = (values: Float32Array, translationScale: number) => {
    const result = new Float32Array(values.length);
    for(let i=0;i<values.length;i+=3)result.set(mapProjectVector(matrix,[values[i],values[i+1],values[i+2]],translationScale),i);
    return result;
  };
  return {...snapshot,bounds:null,fullBounds:null,positions:transform(snapshot.positions,1),
    tentativePositions:transform(snapshot.tentativePositions,1),normals:transform(snapshot.normals,0),
    manualControlPoints:snapshot.manualControlPoints.map(point=>({...point,position:mapProjectVector(matrix,point.position,1)})),
    operatorEdges:snapshot.operatorEdges.map(edge=>({...edge,start:mapProjectVector(matrix,edge.start,1),end:mapProjectVector(matrix,edge.end,1)}))};
}

function measuredSurface(snapshot: ScanPointCloudSnapshot): ScanPointCloudSnapshot {
  // A rotated voxel centre does not certify the whole target voxel (free space, signed distance or UNKNOWN envelope).
  const empty = new Float32Array();
  return {...snapshot,freeAirPositions:empty,occupiedSurfacePositions:empty,unknownCandidatePositions:empty,occupiedSurfaceHitViews:undefined,
    knownFreeVoxelCount:0,occupiedSurfaceVoxelCount:0,unknownCandidateVoxelCount:0,
    occupancyEnvelopeBounds:null,occupancySolverCandidateBelowSurfaceMeters:0,occupancyEnvelopeComponentCount:0,
    occupancyQuarantinedSurfaceComponentCount:0,occupancyQuarantinedSurfacePointCount:0,occupancyBridgeRescanComponentCount:0,
    occupancyBridgeEvidenceTruncated:false,occupancyCellsSaturated:false,occupancyDroppedCellUpdates:0,
    tsdfPositions:empty,tsdfNormals:empty,tsdfConfidence:empty,tsdfResidualMeters:empty,tsdfNormalConfidence:empty,
    tsdfCoverageConfidence:empty,tsdfCoverageReady:new Uint8Array(),tsdfPointCount:0};
}

async function decodeFragments(base: StoredSpatialFragment, extension: StoredSpatialFragment) {
  const decode = async (bytes: StoredSpatialFragment['bytes']) => {
    if (bytes instanceof Blob && bytes.size > MAX_SCAN_ARTIFACT_BYTES) throw new Error('Spatial fragment exceeds the scan artifact budget.');
    return decodeScanArtifact(bytes instanceof Blob ? new Uint8Array(await bytes.arrayBuffer()) : bytes);
  };
  try { return await Promise.all([decode(base.bytes),decode(extension.bytes)]); }
  catch { return null; }
}
