import { useCallback, useEffect, useMemo, useRef, useState } from 'react'
import {
  Alert,
  Button,
  Card,
  Checkbox,
  Col,
  Empty,
  Input,
  Modal,
  Row,
  Segmented,
  Select,
  Space,
  Spin,
  Table,
  Tag,
  Typography,
  message,
} from 'antd'
import {
  CloudUploadOutlined,
  DownloadOutlined,
  FolderOpenOutlined,
  InboxOutlined,
  ReloadOutlined,
  SearchOutlined,
} from '@ant-design/icons'
import dayjs from 'dayjs'
import {
  apiProgramAudit,
  apiProgramCachedFiles,
  apiProgramDownload,
  apiProgramJob,
  apiProgramMachines,
  apiProgramRefresh,
  apiProgramReveal,
  apiProgramSearch,
  apiProgramUploadConfirm,
  apiProgramUploadPrepare,
  type ProgramAuditItem,
  type ProgramCachedFile,
  type ProgramItem,
  type ProgramJob,
  type ProgramMachine,
  type ProgramUploadPrepareResult,
} from '../api'

const { Text } = Typography

const fmtTime = (ts?: number) => (ts ? dayjs.unix(ts).format('YYYY-MM-DD HH:mm:ss') : '未刷新')

const fmtSize = (n: number) => {
  if (n < 1024) return `${n} B`
  if (n < 1024 * 1024) return `${(n / 1024).toFixed(1)} KB`
  return `${(n / 1024 / 1024).toFixed(2)} MB`
}

const sleep = (ms: number) => new Promise((r) => setTimeout(r, ms))

const errText = (e: unknown) => (e instanceof Error ? e.message : String(e))

const bytesToHex = (bytes: Uint8Array) => {
  let out = ''
  for (let i = 0; i < bytes.length; i++) out += bytes[i].toString(16).padStart(2, '0')
  return out
}

export default function Programs() {
  const [machines, setMachines] = useState<ProgramMachine[]>([])
  const [machinesErr, setMachinesErr] = useState('')
  const [selectedMachine, setSelectedMachine] = useState('')
  const [selectedPath, setSelectedPath] = useState(0)
  const [category, setCategory] = useState('')
  const [axis, setAxis] = useState('')
  const [q, setQ] = useState('')
  const [debouncedQ, setDebouncedQ] = useState('')
  const [items, setItems] = useState<ProgramItem[]>([])
  const [total, setTotal] = useState(0)
  const [page, setPage] = useState(1)
  const [pageSize] = useState(100)
  const [loading, setLoading] = useState(false)
  const [searchErr, setSearchErr] = useState('')
  const [reloadKey, setReloadKey] = useState(0)
  const [job, setJob] = useState<ProgramJob | null>(null)
  const [refreshBusy, setRefreshBusy] = useState('')
  const [downloadBusy, setDownloadBusy] = useState('')
  const [lastDownload, setLastDownload] = useState<{
    fileId: number
    label: string
    path: string
    size: number
  } | null>(null)
  const [revealBusy, setRevealBusy] = useState(false)
  const [audit, setAudit] = useState<ProgramAuditItem[]>([])

  const [uploadOpen, setUploadOpen] = useState(false)
  const [uploadBusy, setUploadBusy] = useState(false)
  const [uploadErr, setUploadErr] = useState('')
  const [uploadMachine, setUploadMachine] = useState('')
  const [uploadPath, setUploadPath] = useState(1)
  const [uploadProgNo, setUploadProgNo] = useState('')
  const [uploadFileName, setUploadFileName] = useState('')
  const [uploadHex, setUploadHex] = useState('')
  const [uploadSize, setUploadSize] = useState(0)
  const [prepared, setPrepared] = useState<ProgramUploadPrepareResult | null>(null)
  const [confirmOpen, setConfirmOpen] = useState(false)
  const [verifyChecked, setVerifyChecked] = useState(false)
  const [uploadJob, setUploadJob] = useState<ProgramJob | null>(null)
  const [sourceMode, setSourceMode] = useState<'cached' | 'local'>('cached')
  const [cachedFiles, setCachedFiles] = useState<ProgramCachedFile[]>([])
  const [cachedLoading, setCachedLoading] = useState(false)
  const [cachedErr, setCachedErr] = useState('')
  const [cachedQ, setCachedQ] = useState('')
  const [sourceFileId, setSourceFileId] = useState<number | null>(null)
  const [dragOver, setDragOver] = useState(false)
  const fileInputRef = useRef<HTMLInputElement | null>(null)

  const loadMachines = useCallback(() => {
    apiProgramMachines()
      .then((r) => {
        setMachines(r.machines)
        setMachinesErr('')
      })
      .catch((e) => setMachinesErr(errText(e)))
  }, [])

  useEffect(() => {
    loadMachines()
    const t = setInterval(loadMachines, 10000)
    return () => clearInterval(t)
  }, [loadMachines])

  useEffect(() => {
    const t = setTimeout(() => setDebouncedQ(q), 300)
    return () => clearTimeout(t)
  }, [q])

  useEffect(() => {
    setPage(1)
  }, [debouncedQ, selectedMachine, selectedPath, category, axis])

  useEffect(() => {
    let alive = true
    setLoading(true)
    apiProgramSearch({
      q: debouncedQ.trim() || undefined,
      machine: selectedMachine || undefined,
      path: selectedPath || undefined,
      category: category || undefined,
      axis: axis || undefined,
      page,
      page_size: pageSize,
    })
      .then((r) => {
        if (!alive) return
        setItems(r.items)
        setTotal(r.total)
        setSearchErr('')
      })
      .catch((e) => {
        if (alive) setSearchErr(errText(e))
      })
      .finally(() => {
        if (alive) setLoading(false)
      })
    return () => {
      alive = false
    }
  }, [debouncedQ, selectedMachine, selectedPath, category, axis, page, pageSize, reloadKey])

  const pollJob = useCallback(async (id: number, onTick?: (j: ProgramJob) => void) => {
    for (let i = 0; i < 600; i++) {
      const j = await apiProgramJob(id)
      setJob(j)
      onTick?.(j)
      if (['done', 'failed', 'cancelled', 'unknown'].includes(j.state)) return j
      await sleep(1000)
    }
    throw new Error('任务轮询超时')
  }, [])

  const refresh = async (scope: 'all' | 'machine', machine?: string) => {
    const key = scope === 'machine' && machine ? `m:${machine}` : 'all'
    if (refreshBusy) return
    setRefreshBusy(key)
    setJob(null)
    try {
      const r = await apiProgramRefresh(scope, machine)
      message.info(`刷新任务 #${r.job_id} 已提交`)
      const j = await pollJob(r.job_id)
      if (j.state === 'done') message.success('刷新完成')
      else message.error(`刷新${j.state === 'failed' ? '失败' : '已中止'}：${j.error || j.state}`)
      loadMachines()
      setReloadKey((v) => v + 1)
    } catch (e) {
      message.error(errText(e))
    } finally {
      setRefreshBusy('')
    }
  }

  const download = async (item: ProgramItem) => {
    const key = `${item.machine}-${item.path}-${item.prog_no}`
    if (downloadBusy) return
    setDownloadBusy(key)
    try {
      const r = await apiProgramDownload(item.machine, item.path, item.prog_no)
      const j = await pollJob(r.job_id)
      if (j.state !== 'done') throw new Error(j.error || j.state)
      let parsed: { file_id?: number; path?: string; size?: number } = {}
      try {
        parsed = JSON.parse(j.progress) as { file_id?: number; path?: string; size?: number }
      } catch {
        parsed = {}
      }
      const fileId = Number(parsed.file_id || 0)
      if (!fileId) throw new Error('任务结果缺少文件编号')
      setLastDownload({
        fileId,
        label: `${item.machine} · ${item.path_label} · O${item.prog_no}`,
        path: parsed.path || '',
        size: Number(parsed.size || 0),
      })
      setJob(null)
      message.success('已从机床下载并保存到服务器程序缓存目录')
    } catch (e) {
      message.error(`从机床下载失败：${errText(e)}`)
    } finally {
      setDownloadBusy('')
    }
  }

  const revealFolder = async () => {
    if (!lastDownload || revealBusy) return
    setRevealBusy(true)
    try {
      const r = await apiProgramReveal(lastDownload.fileId)
      message.success(`已在服务器打开所在文件夹：${r.folder}`)
    } catch (e) {
      message.error(`打开文件夹失败：${errText(e)}`)
    } finally {
      setRevealBusy(false)
    }
  }

  const currentMachine = useMemo(
    () => machines.find((m) => m.name === selectedMachine),
    [machines, selectedMachine],
  )

  const lastSuccess = useMemo(() => {
    let ts = 0
    for (const m of machines) if (m.last_success_ts > ts) ts = m.last_success_ts
    return ts
  }, [machines])

  const uploadMachines = useMemo(() => machines.filter((m) => m.upload_allowed), [machines])
  const uploadMachineInfo = useMemo(
    () => machines.find((m) => m.name === uploadMachine),
    [machines, uploadMachine],
  )

  const loadCachedFiles = useCallback(() => {
    setCachedLoading(true)
    apiProgramCachedFiles()
      .then((r) => {
        setCachedFiles(r.items)
        setCachedErr('')
      })
      .catch((e) => setCachedErr(errText(e)))
      .finally(() => setCachedLoading(false))
  }, [])

  const openUpload = () => {
    setUploadOpen(true)
    setUploadErr('')
    setPrepared(null)
    setConfirmOpen(false)
    setVerifyChecked(false)
    setUploadJob(null)
    setSourceMode('cached')
    setSourceFileId(null)
    setCachedQ('')
    setUploadFileName('')
    setUploadHex('')
    setUploadSize(0)
    loadCachedFiles()
    const first = uploadMachines[0]
    if (first) {
      setUploadMachine(first.name)
      setUploadPath(1)
    }
  }

  const pickCached = (c: ProgramCachedFile | undefined) => {
    setPrepared(null)
    if (!c) {
      setSourceFileId(null)
      return
    }
    setSourceFileId(c.id)
    setUploadFileName(c.name)
    setUploadSize(c.size)
    setUploadHex('')
    setUploadProgNo(String(c.prog_no))
  }

  const onPickFile = async (file: File | null) => {
    setPrepared(null)
    setSourceFileId(null)
    setSourceMode('local')
    if (!file) {
      setUploadFileName('')
      setUploadHex('')
      setUploadSize(0)
      return
    }
    if (file.size === 0) {
      setUploadErr('所选文件为空')
      return
    }
    try {
      const buf = await file.arrayBuffer()
      const bytes = new Uint8Array(buf)
      setUploadFileName(file.name)
      setUploadSize(bytes.length)
      setUploadHex(bytesToHex(bytes))
      setUploadErr('')
    } catch (e) {
      setUploadErr(`读取文件失败：${errText(e)}`)
    }
  }

  const readDroppedFile = async (dt: DataTransfer | null) => {
    const files = dt?.files
    if (!files || files.length === 0) return
    if (files.length > 1) message.info('一次仅支持选择一个程序文件，已取第一个')
    await onPickFile(files[0])
  }

  const pasteFromClipboardEvent = async (e: ClipboardEvent) => {
    const dt = e.clipboardData
    if (!dt) return
    let picked: File | null = null
    for (const f of Array.from(dt.files || [])) {
      if (f && f.size > 0) {
        picked = f
        break
      }
    }
    let sawFileSignal = !!picked || (dt.types ? Array.from(dt.types).includes('Files') : false)
    if (!picked) {
      for (const it of Array.from(dt.items || [])) {
        if (it.kind === 'file') {
          sawFileSignal = true
          const f = it.getAsFile()
          if (f && f.size > 0) {
            picked = f
            break
          }
        }
      }
    }
    if (!picked) {
      if (sawFileSignal) {
        e.preventDefault()
        message.warning(
          '浏览器未提供剪贴板中的文件内容；请改用拖拽文件到窗口，或点击选择文件（可在资源管理器用「复制文件地址」或直接拖拽）',
        )
      }
      return
    }
    e.preventDefault()
    if (!uploadOpen) openUpload()
    await onPickFile(picked)
  }

  const filteredCached = useMemo(() => {
    const k = cachedQ.trim().toLowerCase()
    if (!k) return cachedFiles
    return cachedFiles.filter((c) => {
      const label = `${c.machine} ${c.path_label} O${c.prog_no} ${c.name}`.toLowerCase()
      return label.includes(k)
    })
  }, [cachedFiles, cachedQ])

  useEffect(() => {
    setConfirmOpen(false)
    setVerifyChecked(false)
  }, [prepared])

  const doPrepare = async () => {
    const prog = Number(uploadProgNo)
    if (!uploadMachine || !Number.isInteger(prog) || prog <= 0) {
      setUploadErr('请选择机台、路径并填写程序号')
      return
    }
    if (sourceMode === 'cached' && !sourceFileId) {
      setUploadErr('请选择已缓存的程序文件')
      return
    }
    if (sourceMode === 'local' && !uploadHex) {
      setUploadErr('请选择/拖入/粘贴要上传的程序文件')
      return
    }
    setUploadBusy(true)
    setUploadErr('')
    setUploadJob(null)
    try {
      const r = await apiProgramUploadPrepare(
        sourceMode === 'cached'
          ? {
              machine: uploadMachine,
              path: uploadPath,
              prog_no: prog,
              file_id: sourceFileId || undefined,
            }
          : {
              machine: uploadMachine,
              path: uploadPath,
              prog_no: prog,
              content_hex: uploadHex,
            },
      )
      setPrepared(r)
      setConfirmOpen(false)
      setVerifyChecked(false)
    } catch (e) {
      setPrepared(null)
      setUploadErr(errText(e))
    } finally {
      setUploadBusy(false)
    }
  }

  const requestConfirm = () => {
    if (!prepared) return
    setVerifyChecked(false)
    setConfirmOpen(true)
  }

  const doConfirm = async () => {
    if (!prepared) return
    if (!verifyChecked) return
    setConfirmOpen(false)
    setUploadBusy(true)
    setUploadErr('')
    try {
      const r = await apiProgramUploadConfirm({
        token: prepared.token,
        confirm: 'UPLOAD',
        overwrite: !!prepared.overwrite_required,
        actor: 'operator',
      })
      const finished = await pollJob(r.job_id, (j) => setUploadJob(j))
      setUploadJob(finished)
      if (finished.state === 'done') {
        message.success('上传到机床完成，回读校验通过')
        loadMachines()
        setReloadKey((v) => v + 1)
      } else {
        setUploadErr(`上传结果：${finished.state} ${finished.error}`)
      }
    } catch (e) {
      setUploadErr(errText(e))
    } finally {
      setUploadBusy(false)
    }
  }

  const showAudit = () => {
    apiProgramAudit()
      .then((r) => setAudit(r.items))
      .catch((e) => message.error(errText(e)))
  }

  /* 支持在资源管理器复制文件后，在程序管理页/上传弹窗按 Ctrl+V 粘贴（使用 paste 事件，不依赖安全上下文） */
  useEffect(() => {
    const handler = (e: ClipboardEvent) => {
      void pasteFromClipboardEvent(e)
    }
    document.addEventListener('paste', handler)
    return () => document.removeEventListener('paste', handler)
  }, [uploadOpen])

  const columns = [
    { title: '机台', dataIndex: 'machine', width: 90 },
    {
      title: '路径',
      dataIndex: 'path_label',
      width: 90,
      render: (v: string) => <Tag>{v}</Tag>,
    },
    {
      title: '程序号',
      dataIndex: 'prog_no',
      width: 110,
      render: (v: number) => <Text code>O{v}</Text>,
    },
    { title: '注释名', dataIndex: 'comment', ellipsis: true },
    {
      title: '大小',
      dataIndex: 'size',
      width: 100,
      render: (v: number) => fmtSize(v),
    },
    {
      title: '缓存时间',
      dataIndex: 'last_seen_ts',
      width: 170,
      render: (v: number) => fmtTime(v),
    },
    {
      title: '操作',
      width: 150,
      render: (_: unknown, item: ProgramItem) => {
        const key = `${item.machine}-${item.path}-${item.prog_no}`
        return (
          <Button
            size="small"
            icon={<DownloadOutlined />}
            loading={downloadBusy === key}
            onClick={() => download(item)}
          >
            从机床下载
          </Button>
        )
      },
    },
  ]

  const uploadPathOptions = (uploadMachineInfo?.path_labels || []).map((label, idx) => ({
    value: idx + 1,
    label: `${label} (路径 ${idx + 1})`,
  }))

  return (
    <Space
      direction="vertical"
      size={16}
      style={{ width: '100%' }}
      onDragOver={(e) => {
        if (e.dataTransfer?.types && Array.from(e.dataTransfer.types).includes('Files')) {
          e.preventDefault()
        }
      }}
      onDrop={(e) => {
        if (!e.dataTransfer?.files?.length) return
        e.preventDefault()
        e.stopPropagation()
        if (!uploadOpen) openUpload()
        void readDroppedFile(e.dataTransfer)
      }}
    >
      {machinesErr && <Alert type="error" showIcon message={`程序服务不可用：${machinesErr}`} />}
      <Row gutter={16}>
        <Col xs={24} md={6}>
          <Card
            size="small"
            title="机台 / 路径"
            extra={
              <Button
                size="small"
                icon={<ReloadOutlined />}
                loading={refreshBusy === 'all'}
                onClick={() => refresh('all')}
              >
                刷新全部
              </Button>
            }
          >
            <div
              onClick={() => {
                setSelectedMachine('')
                setSelectedPath(0)
              }}
              style={{
                padding: '6px 8px',
                cursor: 'pointer',
                borderRadius: 4,
                background: selectedMachine === '' ? 'rgba(22,119,255,0.12)' : undefined,
                fontWeight: selectedMachine === '' ? 600 : 400,
              }}
            >
              全部机台
            </div>
            {machines.map((m) => (
              <div key={m.name} style={{ marginTop: 4 }}>
                <div
                  onClick={() => {
                    setSelectedMachine(m.name)
                    setSelectedPath(0)
                  }}
                  style={{
                    padding: '6px 8px',
                    cursor: 'pointer',
                    borderRadius: 4,
                    background:
                      selectedMachine === m.name ? 'rgba(22,119,255,0.12)' : undefined,
                    fontWeight: selectedMachine === m.name ? 600 : 400,
                    display: 'flex',
                    alignItems: 'center',
                    justifyContent: 'space-between',
                  }}
                >
                  <span>
                    <Tag color={m.last_error ? 'red' : m.last_success_ts ? 'green' : 'default'}>
                      {m.last_error ? '离线/异常' : m.last_success_ts ? '已缓存' : '未刷新'}
                    </Tag>
                    {m.name}
                  </span>
                  <Button
                    size="small"
                    type="text"
                    icon={<ReloadOutlined />}
                    loading={refreshBusy === `m:${m.name}`}
                    onClick={(e) => {
                      e.stopPropagation()
                      refresh('machine', m.name)
                    }}
                  />
                </div>
                <div style={{ padding: '0 8px 4px 12px', fontSize: 12, color: '#888' }}>
                  刷新：{fmtTime(m.last_success_ts)}
                  {m.last_error && <div style={{ color: '#cf1322' }}>{m.last_error}</div>}
                </div>
              </div>
            ))}
            {selectedMachine && currentMachine && (
              <div style={{ marginTop: 10, borderTop: '1px solid #f0f0f0', paddingTop: 8 }}>
                <Text type="secondary" style={{ fontSize: 12 }}>
                  路径过滤
                </Text>
                <div style={{ marginTop: 6 }}>
                  <Space wrap>
                    <Button
                      size="small"
                      type={selectedPath === 0 ? 'primary' : 'default'}
                      onClick={() => setSelectedPath(0)}
                    >
                      全部
                    </Button>
                    {currentMachine.path_labels.map((label, idx) => (
                      <Button
                        key={idx}
                        size="small"
                        type={selectedPath === idx + 1 ? 'primary' : 'default'}
                        onClick={() => setSelectedPath(idx + 1)}
                      >
                        {label}（路径 {idx + 1}）
                      </Button>
                    ))}
                  </Space>
                </div>
              </div>
            )}
          </Card>
        </Col>
        <Col xs={24} md={18}>
          <Card
            size="small"
            title={
              <Space>
                <span>程序缓存</span>
                <Text type="secondary" style={{ fontWeight: 400, fontSize: 12 }}>
                  缓存最近刷新：{fmtTime(lastSuccess)} · 共 {total} 条
                </Text>
              </Space>
            }
            extra={
              <Space>
                <Button icon={<CloudUploadOutlined />} onClick={openUpload}>
                  上传到机床
                </Button>
                <Button onClick={showAudit}>上传审计</Button>
              </Space>
            }
          >
            <Space direction="vertical" size={12} style={{ width: '100%' }}>
              <Space wrap>
                <Input
                  allowClear
                  style={{ width: 320 }}
                  prefix={<SearchOutlined />}
                  placeholder="按注释名模糊搜索（本地缓存，不访问机床）"
                  value={q}
                  onChange={(e) => setQ(e.target.value)}
                />
                <Select
                  style={{ width: 150 }}
                  placeholder="机台类别"
                  allowClear
                  value={category || undefined}
                  onChange={(v) => setCategory(v || '')}
                  options={[
                    { value: 'zxj', label: 'ZXJ 走芯机' },
                    { value: 'zdj', label: 'ZDJ 走刀机' },
                    { value: 'other', label: '其他机台' },
                  ]}
                />
                <Select
                  style={{ width: 130 }}
                  placeholder="主轴/背轴"
                  allowClear
                  value={axis || undefined}
                  onChange={(v) => setAxis(v || '')}
                  options={[
                    { value: 'main', label: '主轴（路径1）' },
                    { value: 'back', label: '背轴（路径2）' },
                  ]}
                />
                <Text type="secondary" style={{ fontSize: 12 }}>
                  类别/轴别按机床名前缀推导；同机床同注释程序相邻排列
                </Text>
              </Space>
              {job && (
                <Alert
                  type={
                    job.state === 'done'
                      ? 'success'
                      : job.state === 'failed' || job.state === 'unknown'
                        ? 'error'
                        : 'info'
                  }
                  showIcon
                  message={`任务 #${job.id} ${job.type}：${job.state} ${job.progress || ''}`}
                  description={job.error || undefined}
                />
              )}
              {lastDownload && (
        <Alert
          type="success"
          showIcon
          closable
          onClose={() => setLastDownload(null)}
          message={`下载完成，已保存到服务器程序缓存目录：${lastDownload.label}`}
          description={
            <Space direction="vertical" size={2}>
              {lastDownload.path && (
                <Text code copyable style={{ fontSize: 12 }}>
                  {lastDownload.path}
                </Text>
              )}
              {lastDownload.size > 0 && (
                <Text type="secondary" style={{ fontSize: 12 }}>
                  共 {fmtSize(lastDownload.size)}；点击右侧按钮将在服务器上打开该文件所在文件夹
                </Text>
              )}
            </Space>
          }
          action={
            <Button
              type="primary"
              size="small"
              icon={<FolderOpenOutlined />}
              loading={revealBusy}
              onClick={revealFolder}
            >
              打开下载文件所在文件夹
            </Button>
          }
        />
      )}
      {searchErr && <Alert type="error" showIcon message={searchErr} />}
              <Table<ProgramItem>
                size="small"
                rowKey={(r) => `${r.machine}-${r.path}-${r.prog_no}`}
                loading={loading}
                columns={columns}
                dataSource={items}
                pagination={{
                  current: page,
                  pageSize,
                  total,
                  showSizeChanger: false,
                  onChange: (p) => setPage(p),
                }}
                locale={{ emptyText: <Empty description="暂无程序缓存" /> }}
              />
              {audit.length > 0 && (
                <Card size="small" title="上传审计（最近 200 条）" extra={<Button size="small" onClick={() => setAudit([])}>收起</Button>}>
                  <Table<ProgramAuditItem>
                    size="small"
                    rowKey={(r) => `${r.ts}-${r.machine}-${r.prog_no}`}
                    pagination={{ pageSize: 5 }}
                    dataSource={audit}
                    columns={[
                      { title: '时间', dataIndex: 'ts', render: (v: number) => fmtTime(v) },
                      { title: '操作人', dataIndex: 'actor' },
                      { title: '机台', dataIndex: 'machine' },
                      { title: '路径', dataIndex: 'path' },
                      { title: '程序号', dataIndex: 'prog_no', render: (v: number) => `O${v}` },
                      { title: '结果', dataIndex: 'result', render: (v: string) => <Tag color={v === 'ok' ? 'green' : v === 'unknown' ? 'orange' : 'red'}>{v}</Tag> },
                      { title: '详情', dataIndex: 'detail' },
                    ]}
                  />
                </Card>
              )}
            </Space>
          </Card>
        </Col>
      </Row>

      <Modal
        open={uploadOpen}
        title="上传到机床（人工确认）"
        width={680}
        onCancel={() => !uploadBusy && setUploadOpen(false)}
        footer={[
          <Button key="cancel" disabled={uploadBusy} onClick={() => setUploadOpen(false)}>
            关闭
          </Button>,
          <Button key="prepare" loading={uploadBusy} onClick={doPrepare} disabled={!!uploadJob && uploadJob.state === 'done'}>
            预检
          </Button>,
          <Button
            key="confirm"
            danger
            type="primary"
            loading={uploadBusy}
            disabled={
              !prepared ||
              uploadBusy ||
              (!!uploadJob && ['done', 'unknown'].includes(uploadJob.state))
            }
            onClick={requestConfirm}
          >
            确认上传到机床
          </Button>,
        ]}
      >
        <Space direction="vertical" size={12} style={{ width: '100%' }}>
          <Alert
            type="warning"
            showIcon
            message="上传会写入机床程序存储区"
            description="仅白名单机台可用。请确认机床处于 EDIT、循环停止、无报警状态，并已核对目标机台、路径、程序号与覆盖风险。"
          />
          {uploadMachines.length === 0 && (
            <Alert
              type="info"
              showIcon
              message="当前没有可上传的机台"
              description="需要在「设置」页开启 programs.upload.enabled 并在 allowed_machines 白名单中填入机台名后才能上传。"
            />
          )}
          <div>
            <div style={{ marginBottom: 6 }}>
              <Text strong>来源程序</Text>
            </div>
            <Segmented
              style={{ marginBottom: 10 }}
              value={sourceMode}
              onChange={(v) => {
                setSourceMode(v as 'cached' | 'local')
                setPrepared(null)
                setUploadErr('')
              }}
              options={[
                { label: '从已缓存程序选择', value: 'cached' },
                { label: '本地文件（拖拽 / 选择 / 粘贴）', value: 'local' },
              ]}
            />
            {sourceMode === 'cached' ? (
              <Space direction="vertical" size={8} style={{ width: '100%' }}>
                <Space wrap>
                  <Input
                    allowClear
                    style={{ width: 280 }}
                    placeholder="搜索机台 / 路径 / 程序号 / 文件名"
                    value={cachedQ}
                    onChange={(e) => setCachedQ(e.target.value)}
                  />
                  <Button size="small" loading={cachedLoading} onClick={loadCachedFiles}>
                    刷新缓存列表
                  </Button>
                </Space>
                {cachedErr && <Alert type="error" showIcon message={cachedErr} />}
                <Select<number>
                  style={{ width: '100%' }}
                  showSearch
                  optionFilterProp="label"
                  loading={cachedLoading}
                  placeholder={
                    cachedFiles.length === 0 && !cachedLoading
                      ? '暂无已缓存程序（先从机床下载程序后再试）'
                      : '从服务器程序缓存目录中选择程序文件'
                  }
                  value={sourceFileId ?? undefined}
                  onChange={(id) => pickCached(cachedFiles.find((c) => c.id === id))}
                  options={filteredCached.map((c) => ({
                    value: c.id,
                    label: `${c.machine} · ${c.path_label} · O${c.prog_no} · ${c.name}（${fmtSize(c.size)}）${c.exists ? '' : ' [磁盘缺失]'}`,
                    disabled: !c.exists,
                  }))}
                />
                {sourceFileId && (
                  <Text type="secondary" style={{ fontSize: 12 }}>
                    已选缓存文件 #{sourceFileId}，预检时将在服务端直接读取该文件内容，不会从浏览器下载。
                  </Text>
                )}
                {cachedLoading && <Spin size="small" />}
              </Space>
            ) : (
              <div
                role="button"
                tabIndex={0}
                onClick={() => fileInputRef.current?.click()}
                onKeyDown={(e) => {
                  if (e.key === 'Enter' || e.key === ' ') {
                    e.preventDefault()
                    fileInputRef.current?.click()
                  }
                }}
                onDragOver={(e) => {
                  e.preventDefault()
                  e.stopPropagation()
                  setDragOver(true)
                }}
                onDragLeave={(e) => {
                  e.stopPropagation()
                  setDragOver(false)
                }}
                onDrop={(e) => {
                  e.preventDefault()
                  e.stopPropagation()
                  setDragOver(false)
                  void readDroppedFile(e.dataTransfer)
                }}
                style={{
                  border: `1px dashed ${dragOver ? '#1677ff' : '#d9d9d9'}`,
                  borderRadius: 8,
                  padding: '18px 12px',
                  textAlign: 'center',
                  cursor: 'pointer',
                  background: dragOver ? 'rgba(22,119,255,0.06)' : undefined,
                }}
              >
                <input
                  ref={fileInputRef}
                  type="file"
                  accept=".nc,.txt,.cnc,.prg"
                  style={{ display: 'none' }}
                  onClick={(e) => e.stopPropagation()}
                  onChange={(e) => {
                    void onPickFile(e.target.files?.[0] || null)
                    e.target.value = ''
                  }}
                />
                <InboxOutlined style={{ fontSize: 28, color: '#1677ff' }} />
                <div style={{ marginTop: 6 }}>拖拽程序文件到此处，或点击选择文件</div>
                <div style={{ marginTop: 4, fontSize: 12, color: '#888' }}>
                  也可以在 Windows 资源管理器复制程序文件后，在本窗口按 Ctrl+V 粘贴
                  （Chrome/Edge 可用；若浏览器未提供剪贴板文件内容，请改用拖拽或选择文件）
                </div>
                {uploadFileName && (
                  <div style={{ marginTop: 8 }}>
                    <Text type="secondary">
                      {uploadFileName}（{fmtSize(uploadSize)}）
                    </Text>
                  </div>
                )}
              </div>
            )}
          </div>
          <Space wrap>
            <Select
              style={{ width: 180 }}
              placeholder="目标机台"
              value={uploadMachine || undefined}
              onChange={(v) => {
                setUploadMachine(v)
                setUploadPath(1)
                setPrepared(null)
              }}
              options={uploadMachines.map((m) => ({
                value: m.name,
                label: m.name,
              }))}
            />
            <Select
              style={{ width: 180 }}
              placeholder="路径"
              value={uploadPath}
              onChange={(v) => {
                setUploadPath(v)
                setPrepared(null)
              }}
              options={
                uploadPathOptions.length > 0
                  ? uploadPathOptions
                  : [{ value: 1, label: '路径 1' }]
              }
            />
            <Input
              style={{ width: 140 }}
              placeholder="目标程序号，如 1234"
              value={uploadProgNo}
              onChange={(e) => {
                setUploadProgNo(e.target.value.replace(/[^0-9]/g, ''))
                setPrepared(null)
              }}
            />
          </Space>
          {sourceMode === 'cached' && uploadFileName && sourceFileId && (
            <Text type="secondary" style={{ fontSize: 12 }}>
              已选缓存文件：{uploadFileName}（{fmtSize(uploadSize)}）
            </Text>
          )}
          {prepared && (
            <Alert
              type={prepared.overwrite_required ? 'warning' : 'info'}
              showIcon
              message={
                prepared.overwrite_required
                  ? `检测到覆盖上传：目标程序 O${prepared.prog_no} 已存在，确认后将先备份再覆盖`
                  : `目标程序 O${prepared.prog_no} 不存在，将新建程序`
              }
              description={
                <div style={{ fontSize: 12 }}>
                  <div>机台：{prepared.machine}</div>
                  <div>路径：{prepared.path}</div>
                  <div>程序：O{prepared.prog_no}{uploadFileName ? `（来源文件：${uploadFileName}）` : ''}</div>
                  <div>上传方式：{prepared.overwrite_required ? '覆盖上传（先备份原程序，再删除并写入新程序）' : '新建程序'}</div>
                  <div>源文件 SHA-256：{prepared.sha256}</div>
                  <div>目标当前 SHA-256：{prepared.target_sha256 || '（不存在）'}</div>
                </div>
              }
            />
          )}
          {uploadErr && <Alert type="error" showIcon message={uploadErr} />}
          {uploadJob && (
            <Alert
              type={
                uploadJob.state === 'done'
                  ? 'success'
                  : uploadJob.state === 'unknown'
                    ? 'warning'
                    : 'info'
              }
              showIcon
              message={`上传任务 #${uploadJob.id}：${uploadJob.state}`}
              description={uploadJob.error || uploadJob.progress || undefined}
            />
          )}
        </Space>
      </Modal>

      <Modal
        open={confirmOpen}
        title="二次确认：上传程序到机床"
        width={560}
        maskClosable={false}
        closable={!uploadBusy}
        onCancel={() => !uploadBusy && setConfirmOpen(false)}
        footer={[
          <Button key="back" disabled={uploadBusy} onClick={() => setConfirmOpen(false)}>
            返回核对
          </Button>,
          <Button
            key="go"
            danger
            type="primary"
            loading={uploadBusy}
            disabled={!verifyChecked}
            onClick={() => {
              void doConfirm()
            }}
          >
            确认上传
          </Button>,
        ]}
      >
        {prepared && (
          <Space direction="vertical" size={12} style={{ width: '100%' }}>
            <Alert
              type={prepared.overwrite_required ? 'error' : 'warning'}
              showIcon
              message={
                prepared.overwrite_required
                  ? `这是覆盖上传：机床 ${prepared.machine} 上的程序 O${prepared.prog_no} 将被替换`
                  : `这是新建上传：机床 ${prepared.machine} 上不存在程序 O${prepared.prog_no}`
              }
              description={
                prepared.overwrite_required
                  ? '上传时会先备份机床上原有的程序，再删除并写入新程序；覆盖后原程序内容将被替换。'
                  : '将在机床上新建该程序；请再次核对机台号与程序名是否正确。'
              }
            />
            <div style={{ fontSize: 14, lineHeight: '28px' }}>
              <div>
                机台号：<Text strong code>{prepared.machine}</Text>
              </div>
              <div>
                路径：<Text strong>{prepared.path}</Text>
              </div>
              <div>
                程序名：<Text strong code>O{prepared.prog_no}</Text>
                {uploadFileName ? <Text type="secondary">（来源文件：{uploadFileName}）</Text> : null}
              </div>
              <div>
                是否覆盖上传：
                {prepared.overwrite_required ? (
                  <Text strong type="danger">是（将覆盖机床上已存在的 O{prepared.prog_no}）</Text>
                ) : (
                  <Text strong type="success">否（新建程序）</Text>
                )}
              </div>
            </div>
            <Checkbox checked={verifyChecked} onChange={(e) => setVerifyChecked(e.target.checked)}>
              我已核对机台号、程序名以及是否覆盖上传，确认无误
            </Checkbox>
          </Space>
        )}
      </Modal>
    </Space>
  )
}
