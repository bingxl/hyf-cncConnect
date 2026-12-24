import { useCallback, useEffect, useState } from 'react'
import {
  Alert,
  Button,
  Card,
  Descriptions,
  Input,
  InputNumber,
  Modal,
  Select,
  Space,
  Switch,
  Tag,
  Typography,
  message,
} from 'antd'
import { ReloadOutlined, SaveOutlined } from '@ant-design/icons'
import { apiSaveSettings, apiSettings, type SettingItem, type SettingsResponse } from '../api'

const { Text, Paragraph } = Typography

type Values = Record<string, string | number | boolean>

export default function Settings() {
  const [data, setData] = useState<SettingsResponse | null>(null)
  const [values, setValues] = useState<Values>({})
  const [loading, setLoading] = useState(false)
  const [saving, setSaving] = useState(false)
  const [err, setErr] = useState('')

  const load = useCallback(async () => {
    setLoading(true)
    try {
      const r = await apiSettings()
      setData(r)
      const v: Values = {}
      for (const it of r.items) v[it.key] = it.value
      setValues(v)
      setErr('')
    } catch (e) {
      setErr(e instanceof Error ? e.message : String(e))
    } finally {
      setLoading(false)
    }
  }, [])

  useEffect(() => {
    load()
  }, [load])

  const setVal = (key: string, val: string | number | boolean) => {
    setValues((prev) => ({ ...prev, [key]: val }))
  }

  const changed = (data?.items || []).filter((it) => it.writable && values[it.key] !== it.value)
  const hasSensitive = changed.some((it) => it.sensitive)

  const doSave = async (confirmSensitive: boolean) => {
    if (!changed.length) {
      message.info('没有需要保存的更改')
      return
    }
    setSaving(true)
    try {
      const payload: Values = {}
      for (const it of changed) payload[it.key] = values[it.key]
      const r = await apiSaveSettings(payload, confirmSensitive)
      setData(r)
      const v: Values = {}
      for (const it of r.items) v[it.key] = it.value
      setValues(v)
      message.success('设置已保存到 config.json，程序服务会自动重载配置')
    } catch (e) {
      message.error(e instanceof Error ? e.message : String(e))
    } finally {
      setSaving(false)
    }
  }

  const onSave = () => {
    if (!hasSensitive) {
      doSave(false)
      return
    }
    Modal.confirm({
      title: '确认修改上传安全设置？',
      content: (
        <div>
          <Paragraph>本次改动包含上传安全相关参数，开启上传将允许向真实机床写入程序。</Paragraph>
          <Paragraph type="danger">
            请确认已核对白名单机台，并在机床处于 EDIT、循环停止、无报警状态下操作。
          </Paragraph>
          <Paragraph type="secondary" style={{ fontSize: 12 }}>
            修改前服务端会自动备份 config.json.bak。
          </Paragraph>
        </div>
      ),
      okText: '确认保存',
      okButtonProps: { danger: true },
      cancelText: '取消',
      onOk: () => doSave(true),
    })
  }

  const renderControl = (it: SettingItem) => {
    const val = values[it.key]
    if (!it.writable) {
      const text = typeof val === 'boolean' ? (val ? 'true' : 'false') : String(val ?? '')
      return <Input value={text} disabled style={{ color: '#888' }} />
    }
    if (it.type === 'bool') {
      return <Switch checked={!!val} onChange={(v) => setVal(it.key, v)} />
    }
    if (it.type === 'int') {
      return (
        <InputNumber
          style={{ width: '100%' }}
          value={Number(val ?? 0)}
          onChange={(v) => setVal(it.key, Number(v ?? 0))}
        />
      )
    }
    if (it.type === 'enum' && it.options?.length) {
      return (
        <Select
          style={{ width: '100%' }}
          value={String(val ?? '')}
          onChange={(v) => setVal(it.key, v)}
          options={it.options.map((o) => ({ value: o, label: o }))}
        />
      )
    }
    return <Input value={String(val ?? '')} onChange={(e) => setVal(it.key, e.target.value)} />
  }

  return (
    <Space direction="vertical" size={16} style={{ width: '100%' }}>
      <Card
        size="small"
        title="系统设置"
        extra={
          <Space>
            <Button size="small" icon={<ReloadOutlined />} loading={loading} onClick={load}>
              重新读取
            </Button>
            <Button
              size="small"
              type="primary"
              icon={<SaveOutlined />}
              loading={saving}
              disabled={!changed.length}
              onClick={onSave}
            >
              保存更改{changed.length ? ` (${changed.length})` : ''}
            </Button>
          </Space>
        }
      >
        <Alert
          type="info"
          showIcon
          message="修改前自动备份 config.json.bak；下载目录、刷新、统计口径与告警为热生效，程序服务会自动重载；端口、数据库等只读项需修改 config.json 并重启对应服务。"
        />
        {data && (
          <Descriptions size="small" style={{ marginTop: 12 }} column={1}>
            <Descriptions.Item label="配置文件路径">
              <Text code>{data.config_path || './config.json'}</Text>
            </Descriptions.Item>
          </Descriptions>
        )}
        {err && <Alert type="error" showIcon message={err} style={{ marginTop: 12 }} />}
      </Card>

      {(data?.groups || []).map((g) => {
        const items = (data?.items || []).filter((it) => it.group === g.key)
        if (!items.length) return null
        return (
          <Card key={g.key} size="small" title={g.label}>
            <Paragraph type="secondary" style={{ marginBottom: 12 }}>
              {g.description}
            </Paragraph>
            <div style={{ display: 'grid', gridTemplateColumns: 'repeat(auto-fill, minmax(420px, 1fr))', gap: 12 }}>
              {items.map((it) => {
                const dirty = it.writable && values[it.key] !== it.value
                return (
                  <div
                    key={it.key}
                    style={{
                      border: '1px solid #f0f0f0',
                      borderRadius: 6,
                      padding: 12,
                      background: dirty ? 'rgba(22,119,255,0.04)' : undefined,
                    }}
                  >
                    <Space size={6} wrap style={{ marginBottom: 6 }}>
                      <Text strong>{it.label}</Text>
                      <Text code style={{ fontSize: 11, color: '#999' }}>
                        {it.key}
                      </Text>
                      {!it.writable && <Tag>只读</Tag>}
                      {it.sensitive && <Tag color="red">敏感</Tag>}
                      {dirty && <Tag color="blue">已修改</Tag>}
                    </Space>
                    <div style={{ marginBottom: 6 }}>{renderControl(it)}</div>
                    <Text type="secondary" style={{ fontSize: 12 }}>
                      {it.hint}
                    </Text>
                  </div>
                )
              })}
            </div>
          </Card>
        )
      })}
    </Space>
  )
}
