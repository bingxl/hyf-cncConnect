import { useEffect, useMemo, useState } from 'react'
import { Card, DatePicker, Segmented, Select } from 'antd'
import dayjs, { type Dayjs } from 'dayjs'
import { ALL_MACHINES, apiMachines } from '../api'
import ShiftView from '../components/ShiftView'

const { RangePicker } = DatePicker

/* 班次日(生产日)折算：
   一个班次日 = 白班 08:30 ~ 次日 08:30。当前“正在进行的白班+夜班循环”所归属的
   生产日期，等于把 now 往回拨 8.5h 后所在的自然日 ——
   - 08:30~次日 08:30 属同一个生产日；
   - 0:00~08:30（还没到今天的白班）仍属于前一天的白班+夜班循环（夜班 20:30 跨夜
     到 08:30 结束）。因此该时段“今日”实际要看的是前一天的白班与夜班。 */
function shiftToday(now: Dayjs): Dayjs {
  return now.subtract(8, 'hour').subtract(30, 'minute').startOf('day')
}

/* 月份/日期文案，例如 “8月31日” */
function fmtMD(d: Dayjs): string {
  return `${d.month() + 1}月${d.date()}日`
}

interface Preset {
  key: string
  label: string
  range: [Dayjs, Dayjs]
}

export default function Stats() {
  const [machines, setMachines] = useState<string[]>([])
  const [machine, setMachine] = useState<string>(ALL_MACHINES)

  /* 默认选中“今日”（= 当前生产日，早于 08:30 时为前一天） */
  const [range, setRange] = useState<[Dayjs, Dayjs]>(() => {
    const t = shiftToday(dayjs())
    return [t, t]
  })

  /* 每次渲染以当前时刻为基准重建快捷段（today 已做 08:30 班次折算） */
  const now = dayjs()
  const today = shiftToday(now)
  const presets: Preset[] = [
    { key: 'today', label: fmtMD(today), range: [today, today] },
    {
      key: 'yesterday',
      label: fmtMD(today.subtract(1, 'day')),
      range: [today.subtract(1, 'day'), today.subtract(1, 'day')],
    },
    { key: '7d', label: '近7天', range: [now.subtract(6, 'day'), now] },
    { key: 'month', label: '本月', range: [now.startOf('month'), now] },
  ]

  /* 只按日期选择：from=开始日 00:00；
     夜班 20:30 跨到次日 08:30，to 需延伸到次日 08:30，否则夜班被截断在 24:00
     （后端按 ws<we 严格判交，白班 08:30 边界不会误入） */
  const from = useMemo(() => range[0].startOf('day').unix(), [range])
  const to = useMemo(
    () => range[1].startOf('day').add(1, 'day').add(8, 'hour').add(30, 'minute').unix(),
    [range],
  )

  useEffect(() => {
    apiMachines()
      .then((r) => setMachines(r.machines.map((m) => m.name)))
      .catch(console.error)
  }, [])

  return (
    <div>
      <Card>
        <div style={{ display: 'flex', gap: 16, flexWrap: 'wrap', alignItems: 'center' }}>
          <Select
            style={{ width: 170 }}
            value={machine}
            onChange={setMachine}
            options={[
              { value: ALL_MACHINES, label: '全部机台' },
              ...machines.map((m) => ({ value: m, label: m })),
            ]}
          />
          <Segmented
            value={presets.find((p) => {
              const [a, b] = p.range
              return a.unix() === range[0].unix() && b.unix() === range[1].unix()
            })?.key}
            onChange={(k) => {
              const found = presets.find((p) => p.key === k)
              if (found) setRange(found.range)
            }}
            options={presets.map((p) => ({ value: p.key, label: p.label }))}
          />
          <RangePicker value={range} onChange={(v) => v && setRange([v[0]!, v[1]!])} />
          <span style={{ color: '#888', fontSize: 12 }}>
            日期为班次日：白班 08:30-20:30、夜班 20:30-次日08:30（周日白班08:30-17:00、无夜班）；
            08:30 前“今日”显示的是前一天的白班+夜班
          </span>
        </div>
      </Card>
      <ShiftView from={from} to={to} machine={machine} />
    </div>
  )
}
