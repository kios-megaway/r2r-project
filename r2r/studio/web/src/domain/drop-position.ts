import type { Position } from './types'

/** Screen -> canvas coordinates for a palette drop, without grid rounding.
 * The node's top-left is anchored at the release point. The viewport rectangle
 * excludes the tool area; pan/zoom are Vue Flow's current viewport transform.
 */
export function dropPosition(
  pointer: Position,
  bounds: { left: number; top: number; width: number; height: number },
  viewport: { x: number; y: number; zoom: number },
): Position | null {
  const values = [pointer.x, pointer.y, bounds.left, bounds.top, bounds.width, bounds.height,
    viewport.x, viewport.y, viewport.zoom]
  if (!values.every(Number.isFinite) || bounds.width <= 0 || bounds.height <= 0 || viewport.zoom <= 0) return null
  const localX = pointer.x - bounds.left, localY = pointer.y - bounds.top
  if (localX < 0 || localY < 0 || localX >= bounds.width || localY >= bounds.height) return null
  const position = { x: (localX - viewport.x) / viewport.zoom, y: (localY - viewport.y) / viewport.zoom }
  // Same range as exported/imported Studio layouts.
  if (Math.abs(position.x) > 100000 || Math.abs(position.y) > 100000) return null
  return position
}
