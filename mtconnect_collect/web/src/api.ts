// API client - talks to webserver (dev: vite proxy /api -> :8088)
const BASE = '/api'

// 加工统计页“全部机床”标记：后端按 machine=ALL 返回全厂汇总
export const ALL_MACHINES = 'ALL'

export interface MachineInfo {
  name: string
  first_ts: number
  last_ts: number
}

export interface SummaryItem {
  machine: string
  mach_sec: number
  power_sec: number
  util_rate: number
  part_total_start: number
  part_total_end: number
  produced: number
  sample_count: number
  machining_count: number
  last: {
    execution: string
    mode: string
    comment: string
    ts: number
  }
}

export interface TimePoint {
  bucket_ts: number
  mach_sec: number
  power_sec?: number
  machining_count: number
  sample_count: number
  produced?: number
  start_total?: number
  end_total?: number
}

export interface ProductItem {
  comment: string
  produced: number
  mach_sec: number
  start_total: number
  end_total: number
  first_ts: number
  last_ts: number
}

export interface LiveItem {
  name: string
  available: boolean
  execution: string
  mode: string
  tmmode: string
  program: string
  comment: string
  part_total: number | null
}

export interface AlarmItem {
  machine: string
  item_id: string
  item_type: string
  state: string
  first_ts: number
  last_ts: number
  end_ts: number | null
  active: number
}

export interface ShiftProduct {
  comment: string
  produced: number
}

export interface ShiftMachine {
  machine: string
  mach_sec: number
  power_sec: number
  util_rate: number
  produced: number
  products: ShiftProduct[]
  /** 班内实际首/末采样时间（秒）与当时的累计件数 */
  coll_start?: number
  coll_end?: number
  start_total?: number
  end_total?: number
  /** 起止边界原因：0按时 1软件(采集断档) 2机床(关机/未开机) */
  start_status?: number
  end_status?: number
}

export interface ShiftItem {
  shift: 'day' | 'night'
  date: string
  date_ts: number
  start: number
  end: number
  ws: number
  we: number
  label: string
  machines: ShiftMachine[]
  fleet: ShiftMachine
}

async function get<T>(path: string): Promise<T> {
  const res = await fetch(BASE + path)
  if (!res.ok) {
    const body = await res.text()
    throw new Error(body || `HTTP ${res.status}`)
  }
  return res.json() as Promise<T>
}

export function apiHealth() {
  return get<{ status: string; db_rows: number; first_sample: number; last_sample: number }>('/health')
}
export function apiMachines() {
  return get<{ machines: MachineInfo[] }>('/machines')
}
export function apiSummary(from: number, to: number) {
  return get<{ items: SummaryItem[] }>(`/stats/summary?from=${from}&to=${to}`)
}
export function apiMachining(from: number, to: number, machine: string, bucket = 1800) {
  return get<{ points: TimePoint[] }>(`/stats/machining?from=${from}&to=${to}&machine=${machine}&bucket=${bucket}`)
}
export function apiProduction(from: number, to: number, machine: string, bucket = 1800) {
  return get<{ points: TimePoint[] }>(`/stats/production?from=${from}&to=${to}&machine=${machine}&bucket=${bucket}`)
}
export function apiProducts(from: number, to: number, machine: string) {
  return get<{ items: ProductItem[] }>(`/stats/products?from=${from}&to=${to}&machine=${machine}`)
}
export function apiLive() {
  return get<{ items: LiveItem[] }>('/live/current')
}
export function apiAlarmsCurrent() {
  return get<{ items: AlarmItem[] }>('/alarms/current')
}
export function apiAlarmsHistory(from: number, to: number, machine?: string) {
  const m =
    machine && machine !== ALL_MACHINES
      ? `&machine=${encodeURIComponent(machine)}`
      : ''
  return get<{ items: AlarmItem[] }>(`/alarms/history?from=${from}&to=${to}${m}`)
}

export function apiShifts(from: number, to: number, machine: string) {
  return get<{ from: number; to: number; shifts: ShiftItem[] }>(
    `/stats/shifts?from=${from}&to=${to}&machine=${encodeURIComponent(machine)}`,
  )
}

/* ---------------- program management ---------------- */

export interface ProgramMachine {
  name: string
  paths: number
  current_path: number
  last_success_ts: number
  last_attempt_ts: number
  last_error: string
  upload_enabled: boolean
  upload_allowed: boolean
  path_labels: string[]
}

export interface ProgramItem {
  machine: string
  path: number
  path_label: string
  prog_no: number
  comment: string
  size: number
  last_seen_ts: number
}

export interface ProgramJob {
  id: number
  type: string
  state: string
  progress: string
  error: string
  created_ts: number
  started_ts: number
  finished_ts: number
}

export interface ProgramCachedFile {
  id: number
  machine: string
  path_no: number
  path_label: string
  prog_no: number
  name: string
  size: number
  sha256: string
  fetched_ts: number
  exists: boolean
}

export interface ProgramUploadPrepareResult {
  token: string
  sha256: string
  size: number
  machine: string
  path: number
  prog_no: number
  target_exists: boolean
  overwrite_required: boolean
  target_sha256: string
}

export interface ProgramAuditItem {
  ts: number
  actor: string
  action: string
  machine: string
  path: number
  prog_no: number
  before_sha: string
  after_sha: string
  result: string
  detail: string
}

async function post<T>(path: string, body: unknown): Promise<T> {
  const res = await fetch(BASE + path, {
    method: 'POST',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify(body),
  })
  if (!res.ok) {
    const text = await res.text()
    let msg = text || `HTTP ${res.status}`
    try {
      const j = JSON.parse(text) as { error?: string }
      if (j.error) msg = j.error
    } catch {
      /* keep raw text */
    }
    throw new Error(msg)
  }
  return res.json() as Promise<T>
}

export function apiProgramMachines() {
  return get<{ machines: ProgramMachine[] }>('/programs/machines')
}

export function apiProgramSearch(params: {
  q?: string
  machine?: string
  path?: number
  category?: string
  axis?: string
  sort?: string
  page?: number
  page_size?: number
}) {
  const sp = new URLSearchParams()
  if (params.q) sp.set('q', params.q)
  if (params.machine) sp.set('machine', params.machine)
  if (params.path) sp.set('path', String(params.path))
  if (params.category) sp.set('category', params.category)
  if (params.axis) sp.set('axis', params.axis)
  if (params.sort) sp.set('sort', params.sort)
  if (params.page) sp.set('page', String(params.page))
  if (params.page_size) sp.set('page_size', String(params.page_size))
  return get<{ total: number; page: number; page_size: number; items: ProgramItem[] }>(
    `/programs?${sp.toString()}`,
  )
}

/* ---------------- settings ---------------- */

export interface SettingItem {
  key: string
  label: string
  group: string
  type: 'string' | 'int' | 'bool' | 'enum' | 'path'
  value: string | number | boolean
  writable: boolean
  sensitive: boolean
  hint: string
  options?: string[]
}

export interface SettingGroup {
  key: string
  label: string
  description: string
}

export interface SettingsResponse {
  config_path: string
  groups: SettingGroup[]
  items: SettingItem[]
}

export function apiSettings() {
  return get<SettingsResponse>('/settings')
}

export function apiSaveSettings(values: Record<string, string | number | boolean>, confirmSensitive = false) {
  return post<SettingsResponse>('/settings', { values, confirm_sensitive: confirmSensitive })
}

export function apiProgramRefresh(scope: 'all' | 'machine', machine?: string) {
  return post<{ job_id: number; reused?: boolean }>('/programs/refresh', {
    scope,
    machine: machine ?? '',
  })
}

export function apiProgramJob(id: number) {
  return get<ProgramJob>(`/programs/jobs/${id}`)
}

export function apiProgramDownload(machine: string, path: number, prog_no: number) {
  return post<{ job_id: number }>('/programs/download', { machine, path, prog_no })
}

/** 在服务器上打开下载文件所在文件夹（资源管理器定位到该文件） */
export function apiProgramReveal(fileId: number) {
  return post<{ file_id: number; folder: string; path: string }>('/programs/reveal', {
    file_id: fileId,
  })
}

export function apiProgramCachedFiles() {
  return get<{ items: ProgramCachedFile[] }>('/programs/cached')
}

export function apiProgramUploadPrepare(payload: {
  machine: string
  path: number
  prog_no: number
  content_hex?: string
  file_id?: number
}) {
  return post<ProgramUploadPrepareResult>('/programs/upload/prepare', payload)
}

export function apiProgramUploadConfirm(payload: {
  token: string
  confirm: string
  overwrite?: boolean
  actor?: string
}) {
  return post<{ job_id: number }>('/programs/upload/confirm', payload)
}

export function apiProgramAudit() {
  return get<{ items: ProgramAuditItem[] }>('/programs/audit')
}
