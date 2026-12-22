export type Dict = Record<string, any>
export interface Port { name: string; type?: string; method?: string; required?: boolean; summary?: string }
export interface Arg { name: string; type?: string; required?: boolean; default?: unknown; enum?: unknown[]; summary?: string }
export interface Spec { version?: string; sourceForm?: 'single-file' | 'package'; emits?: Port[]; requestSchema?: Dict; serviceRequestHints?: Arg[]; supportsService?: boolean; supportsArbitration?: boolean; resultChannels?: Port[]; operationProtocol?: string | null; id: string; summary: string; declared: boolean; args: Arg[]; inputs: Port[]; outputs: Port[]; source: string; sourceHash: string; simulation: boolean }
export interface Issue { severity: 'error' | 'warning' | 'info'; message: string; step?: string; field?: string }
export interface Position { x: number; y: number }
export type View = 'resources' | 'execution' | 'yaml'
export interface Layout { version: 1; tasks: Record<string, Record<string, Record<string, Position>>> }
export interface Binding { port: string; tunnel: string }
