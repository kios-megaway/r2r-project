import data from '../data/catalog.json'
import type { Spec } from './types'
export const specs = data.specs as Spec[]
export const catalog = new Map(specs.map(s => [s.id, s]))
for (const spec of specs) if (spec.version) catalog.set(`${spec.id}@${spec.version}`, spec)
export const catalogOrigin = data.origin
export function category(action: unknown): string {
  if (typeof action !== 'string') return '工具'
  if (/Milestone/.test(action)) return '校验'
  if (/Camera|Image|Observation/.test(action)) return '视觉'
  if (/Goal|Pipeline|OperationDriver|OperationClient/.test(action)) return '编排'
  if (/Joint|Navigation|VLA|ResidentAction/.test(action)) return '动作'
  return '工具'
}
export function title(action: unknown): string {
  if (typeof action !== 'string') return 'action 字段无效'
  const named: Record<string, string> = {
    'R2R.FC.Camera.Capture': '三路相机采集', 'R2R.FC.Goal.WebSocket': '用户目标输入',
    'R2R.FC.Joint.Read': '关节状态读取', 'R2R.FC.Joint.Control': '关节姿态控制',
    'R2R.FC.Navigation.MoveTo': '导航到目标', 'R2R.FC.VLA.Grasp': 'VLA 抓取', 'R2R.FC.VLA.Pack': 'VLA 放置 / 打包',
    'R2R.VLM.Milestone': '视觉阶段校验', 'R2R.VLM.ResidentMilestone': '常驻视觉校验',
    'R2R.Core.OperationPipeline': '常驻操作协调器', 'R2R.Test.CameraStream': '模拟相机流',
    'R2R.Test.ResidentAction': '模拟常驻动作', 'R2R.Test.OperationClient': '操作请求客户端',
  }
  return named[action] || action.split('.').slice(-2).join(' · ')
}
