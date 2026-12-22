import type { Spec } from './types'

export const tokenKinds = ['plain','comment','string','number','keyword','definition','self','operator'] as const
export type TokenKind = typeof tokenKinds[number]
export interface SourceSegment { kind: TokenKind; text: string }
export interface SourceSnapshot { source: string; sourceHash: string; segments: SourceSegment[]; warning: string }

/** Only catalog snapshots can be requested; never accept an arbitrary filesystem path. */
export function snapshotUrl(spec: Spec, base: string): string {
  if(!/^[a-f0-9]{64}$/.test(spec.sourceHash))throw new Error('原语源码快照标识无效。')
  return `${base}primitive-sources/${spec.sourceHash}.json`
}
export function parseSourceSnapshot(value: unknown, spec: Spec): SourceSnapshot {
  const data=value as Partial<SourceSnapshot>|null
  if(!data || data.source!==spec.source || data.sourceHash!==spec.sourceHash || !Array.isArray(data.segments) || typeof data.warning!=='string')
    throw new Error('源码快照与原语目录不一致，请重新同步快照。')
  let length=0
  if(data.segments.length>100000)throw new Error('源码快照过大，无法显示。')
  for(const segment of data.segments){
    if(!segment || !tokenKinds.includes(segment.kind) || typeof segment.text!=='string')throw new Error('源码快照格式无效。')
    length+=segment.text.length
  }
  if(length>1024*1024)throw new Error('源码快照过大，无法显示。')
  return data as SourceSnapshot
}

/** Authoring form is presentation metadata; calls and contracts stay identical. */
export function primitiveSourceForm(spec: Pick<Spec, 'source' | 'sourceForm'>): 'single-file' | 'package' {
  if(spec.sourceForm)return spec.sourceForm
  return /(?:^|\/)R2R_[^/]+\/(?:primitive|__init__)\.py$/.test(spec.source)?'package':'single-file'
}
