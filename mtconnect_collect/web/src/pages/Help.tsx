import { Anchor, Card, Descriptions, Divider, Space, Tag, Typography } from 'antd'

const { Title, Paragraph, Text } = Typography

const toc = [
  { key: 'overview', title: '总览' },
  { key: 'stats', title: '加工统计' },
  { key: 'programs', title: '程序管理' },
  { key: 'live', title: '实时状态' },
  { key: 'alarms', title: '报警' },
  { key: 'settings', title: '设置' },
  { key: 'faq', title: '常见问题' },
]

function Section({ id, title, children }: { id: string; title: string; children: React.ReactNode }) {
  return (
    <Card id={id} title={<Title level={5} style={{ margin: 0 }}>{title}</Title>} style={{ marginBottom: 16 }}>
      {children}
    </Card>
  )
}

export default function Help() {
  return (
    <div style={{ display: 'flex', gap: 24, alignItems: 'flex-start' }}>
      <div style={{ width: 180, flexShrink: 0, position: 'sticky', top: 24 }}>
        <Card size="small" title="使用说明目录">
          <Anchor
            targetOffset={90}
            items={toc.map((t) => ({ key: t.key, href: `#${t.key}`, title: t.title }))}
          />
        </Card>
      </div>
      <div style={{ flex: 1, minWidth: 0 }}>
        <Card size="small" style={{ marginBottom: 16 }}>
          <Title level={4} style={{ marginBottom: 8 }}>
            机床数据浏览 · 使用说明
          </Title>
          <Paragraph type="secondary" style={{ marginBottom: 0 }}>
            本系统基于 MTConnect 采集各机床实时状态，提供总览、班次统计、程序管理、实时状态、报警与设置功能。
            数据由采集服务持续写入 SQLite 统计库，首页与统计页按下方口径展示。
          </Paragraph>
        </Card>

        <Section id="overview" title="一、总览">
          <Paragraph>
            展示最近 N 小时（默认 24 小时，可在「设置 → web.dashboard_range_hours」调整）的全厂运行概况，每 30 秒自动刷新一次，也可点击「刷新」立即更新。
          </Paragraph>
          <Descriptions size="small" column={1} bordered>
            <Descriptions.Item label="指标卡">机床总数、总加工时长、总产量、在线/加工中台数</Descriptions.Item>
            <Descriptions.Item label="各机床加工时长与产量">横向对比图，直观看哪台机床加工时间多、产量高</Descriptions.Item>
            <Descriptions.Item label="实时运行状态">每台机床当前状态、模式、程序号与产品注释</Descriptions.Item>
            <Descriptions.Item label="机床汇总表">按机床列出加工时长、开机时长、利用率、产量与最新注释</Descriptions.Item>
          </Descriptions>
          <Divider />
          <Text strong>统计口径：</Text>
          <Paragraph style={{ marginTop: 6 }}>
            <ul style={{ margin: 0, paddingLeft: 20 }}>
              <li><Text strong>加工中</Text>：执行状态 ACTIVE 且模式 AUTOMATIC（自动模式实际运行，不按 tmmode 过滤）。</li>
              <li><Text strong>加工时间</Text>：相邻样本时间差累加（样本 i 加工中则累加 ts[i+1]-ts[i]），对缺行比“样本数×间隔”更稳健。</li>
              <li><Text strong>开机时间</Text>：Availability=AVAILABLE 的相邻样本时间差累加；关机/断联样本与超过 <Text code>{'stats.power_gap_max'}</Text> 秒的采样间隔不计入。</li>
              <li><Text strong>利用率</Text> = 加工时间 / 开机时间。</li>
              <li><Text strong>产量</Text>：part_total 正增量求和（上升才累加差值），兼容计数清零/断电重启。</li>
            </ul>
          </Paragraph>
        </Section>

        <Section id="stats" title="二、加工统计">
          <Paragraph>按班次展示加工时长、开机时长、利用率、产量与分产品件数。</Paragraph>
          <Descriptions size="small" column={1} bordered>
            <Descriptions.Item label="机台选择">可切换「全部机台」或单台机床；全部机台时同时给出全厂合计</Descriptions.Item>
            <Descriptions.Item label="日期预设">今天、昨天、近 7 天、本月，也可用日期范围选择器自定义</Descriptions.Item>
            <Descriptions.Item label="班次日说明">
              白班 08:30-20:30、夜班 20:30-次日 08:30；周日白班 08:30-17:00、无夜班。
              08:30 前进入「今日」，看到的是前一天的白班+夜班。
            </Descriptions.Item>
            <Descriptions.Item label="图表与明细">
              各班次加工时长与产量、各班次利用率、分产品件数堆叠图，以及每班次各机台明细表（含起止边界原因）
            </Descriptions.Item>
            <Descriptions.Item label="产品定义">产品 = 当前运行程序的注释（comment）；同一产品多次运行合并累计</Descriptions.Item>
          </Descriptions>
        </Section>

        <Section id="programs" title="三、程序管理">
          <Paragraph>
            展示本地缓存的机床程序目录（由 program_service 定时从 FANUC 采集器同步），检索与筛选不访问机床。
          </Paragraph>
          <Descriptions size="small" column={1} bordered>
            <Descriptions.Item label="机台 / 路径树">
              左侧选择机台与路径（走芯机路径 1=主轴、路径 2=背轴）；机台标签显示「已缓存 / 离线·异常 / 未刷新」。
              可点「刷新全部」或机台旁刷新按钮重新拉取目录。
            </Descriptions.Item>
            <Descriptions.Item label="类别与轴筛选">
              顶部「机台类别」按机床名前缀识别：<Tag>ZXJ</Tag> 走芯机、<Tag>ZDJ</Tag> 走刀机、其他；
              「主轴/背轴」仅对 ZXJ 生效（主轴=路径 1，背轴=路径 2）。筛选与路径树、注释搜索可组合使用。
            </Descriptions.Item>
            <Descriptions.Item label="注释搜索">按程序注释模糊匹配（本地缓存，不访问机床），输入后自动防抖查询</Descriptions.Item>
            <Descriptions.Item label="列表排序">
              默认按「机床 → 注释 → 路径 → 程序号」排序，使同机床同注释的程序紧挨在一起；
              可在「设置 → programs.default_sort」切回按路径与程序号排序。
            </Descriptions.Item>
            <Descriptions.Item label="从机床下载">
              点击行末「从机床下载」读取该程序并直接保存到服务器存档根目录（不再触发浏览器下载）。
              完成后页面显示保存路径与「打开下载文件所在文件夹」按钮，点击后由服务器打开资源管理器并选中该文件。
              归档结构：<Text code>download_dir/zdj/机床名/O程序号</Text>（走刀机），
              <Text code>download_dir/zxj/机床名/主轴或背轴/O程序号</Text>（走芯机），
              其他前缀落入 <Text code>other/</Text> 兜底目录。
            </Descriptions.Item>
            <Descriptions.Item label="上传到机床（高风险）">
              入口始终可见；实际可上传机台受「设置 → 上传安全」开关与白名单限制。流程：
              选择来源程序（「从已缓存程序选择」服务端缓存文件，或「本地文件」点击选择 / 拖拽 / 粘贴）
              → 选目标机台、路径、程序号 → 预检（核对 SHA-256、程序格式与覆盖风险；若目标程序已存在会显示「检测到覆盖上传」提醒）
              → 点击「确认上传到机床」，在二次确认弹窗中核对机台号、程序名以及是否覆盖上传并勾选确认
              → 点击「确认上传」，无需再输入操作员或 UPLOAD。
              上传内容会自动规范化（统一换行、补齐 O 程序号行与 % 结束标记）；
              机台需处于运行停止、无急停/报警、非 MDI 模式（建议 EDIT），并解除程序保护。
              覆盖已有程序时服务端先备份、删除旧程序再写入并回读校验，写入失败会自动尝试恢复旧程序。
              错误信息会附带 FOCAS 返回码（如 EW_PROT 表示写保护），详细日志见 log/program_service.log。
              本地文件支持拖入上传弹窗，也支持在 Windows 资源管理器复制文件后按 Ctrl+V 粘贴
              （Chrome/Edge 的 paste 事件；若浏览器未提供文件内容请改用拖拽或选择）。
            </Descriptions.Item>
          </Descriptions>
        </Section>

        <Section id="live" title="四、实时状态">
          <Paragraph>
            直接转发 MTConnect Agent 的 <Text code>/current</Text> 快照，展示各机床实时运行信息。
          </Paragraph>
          <Descriptions size="small" column={1} bordered>
            <Descriptions.Item label="状态筛选">全部 / 加工中 / 待机 / 停止 / 暂停 / 离线，按钮上的数字为当前台数</Descriptions.Item>
            <Descriptions.Item label="字段含义">
              execution：ACTIVE 加工中、READY 待机、STOPPED 停止、INTERRUPTED 暂停、UNAVAILABLE 离线；
              mode：AUTOMATIC/MANUAL/MDI；tmmode：车铣模式；program：当前程序号；
              comment：产品注释；part_total：累计件数。
            </Descriptions.Item>
          </Descriptions>
        </Section>

        <Section id="alarms" title="五、报警">
          <Descriptions size="small" column={1} bordered>
            <Descriptions.Item label="当前报警">未恢复的 Fault / Warning / Failed 条件与急停（EmergencyStop），由采集服务实时入库</Descriptions.Item>
            <Descriptions.Item label="历史报警">默认最近 24 小时，可按时间范围与机床筛选，包含已恢复记录（end_ts 非空）</Descriptions.Item>
            <Descriptions.Item label="报警唯一性">以「机床 + item_id + 首次发生时间」识别一次报警，恢复后再次触发生成新记录</Descriptions.Item>
          </Descriptions>
        </Section>

        <Section id="settings" title="六、设置">
          <Paragraph>
            分组管理业务与运行参数，保存时自动备份 <Text code>config.json.bak</Text>。
          </Paragraph>
          <Descriptions size="small" column={1} bordered>
            <Descriptions.Item label="程序与存储">
              下载存档根目录、自动刷新周期与抖动、刷新并发数、FOCAS 调用间隔、目录分页大小、
              程序列表每页条数、默认排序方式。
            </Descriptions.Item>
            <Descriptions.Item label="界面与统计">
              统计默认分桶秒数、总览默认时间窗小时数。
            </Descriptions.Item>
            <Descriptions.Item label="采集口径与告警">
              采样断联阈值（秒）、告警 Webhook URL（留空关闭）、重复告警间隔（分钟）。
              断联阈值改变会影响之后的加工/开机时长统计口径。
            </Descriptions.Item>
            <Descriptions.Item label="上传安全（敏感）">
              上传总开关（默认关闭）、允许上传的机台白名单、单程序最大字节。修改时须二次确认。
            </Descriptions.Item>
            <Descriptions.Item label="只读项">
              端口、数据库、agent 目录、日志目录等基础设施参数仅展示，需修改 config.json 并重启对应服务。
            </Descriptions.Item>
            <Descriptions.Item label="生效范围">
              下载目录、刷新、列表、统计口径、告警、上传开关保存后立即生效（program_service 自动检测配置变更并重载）；
              端口/数据库等只读项需重启服务。
            </Descriptions.Item>
          </Descriptions>
        </Section>

        <Section id="faq" title="七、常见问题">
          <Paragraph>
            <Space direction="vertical" size={10} style={{ width: '100%' }}>
              <div>
                <Text strong>Q：通过 Tailscale 远程访问页面标题出来了，但一直加载中？</Text>
                <div style={{ paddingLeft: 16 }}>
                  HTML 已到达但JS/API 慢，多为设备间走 DERP 中继且程序包未压缩导致。
                  可尝试开启 UPnP/放行 UDP 41641 促进直连，或在本机局域网内使用。
                </div>
              </div>
              <div>
                <Text strong>Q：点击「从机床下载」后文件存到哪里？</Text>
                <div style={{ paddingLeft: 16 }}>
                  存到「设置 → 下载存档根目录」对应分类目录（zdj / zxj / other），不再从浏览器下载；
                  下载完成后点击「打开下载文件所在文件夹」，服务器会打开资源管理器并选中该文件。
                  历史文件以程序库 files.storage_path 记录的路径为准。
                </div>
              </div>
              <div>
                <Text strong>Q：为什么「上传到机床」里没有可选机台？</Text>
                <div style={{ paddingLeft: 16 }}>
                  上传默认关闭，且仅白名单机台可用。需管理员在「设置 → 上传安全」开启并填写机台白名单，二次确认后生效。
                  弹窗中仍可先查看/选择已缓存程序与本地文件。
                </div>
              </div>
              <div>
                <Text strong>Q：程序列表为什么没有马上反映机床最新程序？</Text>
                <div style={{ paddingLeft: 16 }}>
                  列表来自本地缓存，刷新按「自动刷新周期」执行；可点「刷新全部」或对应机台的刷新按钮手动同步。
                </div>
              </div>
              <div>
                <Text strong>Q：修改设置后需要重启服务吗？</Text>
                <div style={{ paddingLeft: 16 }}>
                  可写项热生效；若调整了端口、数据库路径或日志目录（只读项），需修改 config.json 后用 mtc_ctl 重启对应服务。
                </div>
              </div>
            </Space>
          </Paragraph>
        </Section>
      </div>
    </div>
  )
}
