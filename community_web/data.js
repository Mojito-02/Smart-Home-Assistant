/* 知微智居 · 社区服务端 —— 预置演示数据
 *
 * ★ 这就是"预留的上行接口"：将来设备侧经 message_bus / mqtt_channel 上行事件摘要后，
 *   只需替换本文件的 window.ZW_STATE（字段形状保持不变），三个页面一行都不用改。
 *
 * 字段命名一律对齐设备真实工具返回，不新造字段：
 *   diagnose_environment → comfort / light_level / proximity_cm / proximity_near /
 *                          sgp30_quality / sgp30_usable / auto_led / recommended_led_name ...
 *   aircon_control       → sent / scene_id / rc / mode / temperature_c / is_off
 *
 * ⚠️ 本文件全部为**演示样例数据**，非实测运营数据。页面右上角已标注"演示数据"。
 * ⚠️ 不含任何老人个人身份信息（不采集身份证号、病史、用药等）。
 */

window.ZW_STATE = {
  meta: {
    site: "滨江社区 3 号楼",
    updatedAt: "2026-09-18 14:35",
    demoData: true
  },

  /* ---------- 总览指标 ---------- */
  summary: {
    terminalsOnline: 13,
    terminalsTotal: 14,
    eventsToday: 7,
    pendingAccept: 2,
    avgResponseSec: 252,
    deliveryRate: 100,
    completionRate: 93
  },

  /* ---------- 环境摘要：以结论为主，数值仅作最近一次抽样 ---------- */
  env: {
    unit: "3-2-401",
    terminalId: "ZW-3-2-401",
    online: true,
    reportedAgoMin: 2,
    conclusion: "偏热",
    conclusionKey: "warn",
    qualityLine: "三路数据可用；空气质量数据有效",
    items: [
      { k: "温度", c: "偏热", level: "warn", v: "32.3 ℃" },
      { k: "湿度", c: "舒适", level: "ok", v: "40.4 %RH" },
      { k: "光照", c: "昏暗", level: "warn", v: "167 lx" },
      { k: "接近", c: "未检测到", level: "na", v: "20.0 cm" },
      { k: "空气质量", c: "数据有效", level: "ok", v: "449 ppm / 51 ppb" }
    ],
    fields:
      'comfort: "hot" · temperature_c: 32.29 · humidity_percent: 40.42 · ' +
      'light_level: "dim" · light_lux: 166.69 · proximity_near: false · ' +
      'sgp30_quality: "VALID" · sgp30_usable: true · auto_led: true · recommended_led_name: "white_dim"'
  },

  /* 第二户：空气质量通道降级——用于展示"数据不可信不参与结论、其余照常" */
  envDegraded: {
    unit: "3-1-202",
    terminalId: "ZW-3-1-202",
    online: true,
    reportedAgoMin: 41,
    conclusion: "空气质量数据不可用",
    conclusionKey: "na",
    qualityLine: "温湿度与光照正常；空气质量通道通信异常，已降级",
    items: [
      { k: "温度", c: "舒适", level: "ok", v: "26.8 ℃" },
      { k: "湿度", c: "舒适", level: "ok", v: "48.2 %RH" },
      { k: "光照", c: "明亮", level: "ok", v: "312 lx" },
      { k: "接近", c: "未检测到", level: "na", v: "20.0 cm" },
      { k: "空气质量", c: "数据不可用", level: "na", v: "—" }
    ],
    fields:
      'sgp30_quality: "IO_ERROR" · sgp30_usable: false · sgp30_age_ms: 171790 · ' +
      'sgp30_last_error: -1 · temperature_c: 26.8 · humidity_percent: 48.2 · light_level: "bright"',
    degradeNote:
      "不可信数据不参与结论生成，改以原始值字段单独标注；温度、湿度与光照判断照常进行。"
  },

  /* ---------- 事件队列 ---------- */
  events: [
    {
      id: "EV-20260918-0042",
      unit: "3-2-401",
      terminal: "ZW-3-2-401",
      grade: "community",
      gradeText: "需要社区介入",
      summary: "室温持续偏高，本地红外调节后未回落",
      deviceState: "终端在线 · 空调场景已下发（sent: true, rc: 0）· 室温未回落",
      need: "需上门确认空调是否实际响应",
      time: "14:22",
      states: { generated: true, delivered: true, accepted: false },
      acceptedBy: null,
      upgraded: true,
      upgradeNote: "距首次通知 34 分钟无人接单，已提升优先级并通知社区值班",
      chain: [
        {
          name: "Round 1 · 判据读取",
          ms: 320,
          tools: [
            { name: "diagnose_environment", ms: 12, ok: true,
              fields: 'comfort: "hot" · temperature_c: 32.29 · light_level: "dim" · proximity_near: false · sgp30_usable: true' }
          ]
        },
        {
          name: "Round 2 · 动作下发",
          ms: 1180,
          tools: [
            { name: "aircon_control", ms: 380, ok: true,
              fields: 'sent: true · scene_id: 1 · rc: 0 · mode: 2 · temperature_c: 26 · is_off: false' }
          ]
        }
      ],
      chainNote: "以上均为工具返回字段原文。结论只引用字段，不由模型复述。"
    },
    {
      id: "EV-20260918-0038",
      unit: "3-1-202",
      terminal: "ZW-3-1-202",
      grade: "family",
      gradeText: "需要家属关注",
      summary: "空气质量数据不可用，已降级运行",
      deviceState: "终端在线 · 空气质量通道通信异常（sgp30_quality: \"IO_ERROR\"）",
      need: "需家属知悉：空气质量暂不可用，温湿度与光照仍正常",
      time: "13:48",
      states: { generated: true, delivered: true, accepted: false },
      acceptedBy: null,
      upgraded: false,
      upgradeNote: "",
      chain: [
        {
          name: "Round 1 · 判据读取",
          ms: 290,
          tools: [
            { name: "diagnose_environment", ms: 15, ok: true,
              fields: 'sgp30_quality: "IO_ERROR" · sgp30_usable: false · sgp30_age_ms: 171790 · temperature_c: 30.03 · light_level: "bright"' }
          ]
        }
      ],
      chainNote: "数据不可用时不参与结论生成，改以原始值字段单独标注；其余指标照常可用。"
    },
    {
      id: "EV-20260918-0026",
      unit: "3-3-202",
      terminal: "ZW-3-3-202",
      grade: "family",
      gradeText: "需要家属关注",
      summary: "室温持续偏高，本地红外调节后已回落",
      deviceState: "终端在线 · 空调场景已下发（sent: true, rc: 0）· 室温回落至 28.4 ℃",
      need: "家属知悉即可，暂无需上门",
      time: "12:05",
      states: { generated: true, delivered: true, accepted: true },
      acceptedBy: "家属（已确认）",
      upgraded: false,
      upgradeNote: "",
      chain: [
        {
          name: "Round 1 · 判据读取",
          ms: 300,
          tools: [
            { name: "diagnose_environment", ms: 14, ok: true,
              fields: 'comfort: "hot" · temperature_c: 30.62 · light_level: "dim"' }
          ]
        },
        {
          name: "Round 2 · 动作下发",
          ms: 1240,
          tools: [
            { name: "aircon_control", ms: 402, ok: true,
              fields: 'sent: true · scene_id: 1 · rc: 0 · mode: 2 · temperature_c: 26' }
          ]
        }
      ],
      chainNote: "本事件已由家属接单，接单入口对该事件关闭；后续处置结果将写入归档。"
    },
    {
      id: "EV-20260918-0019",
      unit: "3-1-105",
      terminal: "ZW-3-1-105",
      grade: "family",
      gradeText: "需要家属关注",
      summary: "终端离线超过 30 分钟，事件已本地缓存待补发",
      deviceState: "终端离线 · 本地缓存 1 条事件 · 网络恢复后自动补发",
      need: "需家属确认家中网络或供电是否正常",
      time: "10:16",
      states: { generated: true, delivered: false, accepted: false },
      acceptedBy: null,
      upgraded: false,
      upgradeNote: "网络中断时事件在本地缓存，恢复后补发——因此本条「已送达服务端」为空",
      chain: [
        {
          name: "Round 1 · 本地判断",
          ms: 260,
          tools: [
            { name: "diagnose_environment", ms: 11, ok: false,
              fields: 'ok: false · shtc3_ret: -1 · ltr553_ret: -1 · sgp30_ret: -1（链路不可达）' }
          ]
        }
      ],
      chainNote: "链路不可达时不上报脏数据；事件在终端本地生成并缓存，网络恢复后补发。"
    },
    {
      id: "EV-20260918-0011",
      unit: "3-2-105",
      terminal: "ZW-3-2-105",
      grade: "local",
      gradeText: "本地自动处理",
      summary: "检测到室内偏暗，已按既有授权自动调节灯光",
      deviceState: "终端在线 · 灯光自动调节已执行（auto_led: true）",
      need: "无需人工介入，仅作记录",
      time: "11:05",
      states: { generated: true, notUploaded: true },
      acceptedBy: "系统 · 本地处置",
      upgraded: false,
      upgradeNote: "",
      chain: [
        {
          name: "Round 1 · 判据读取与执行",
          ms: 240,
          tools: [
            { name: "diagnose_environment", ms: 13, ok: true,
              fields: 'light_level: "dim" · light_lux: 166.69 · auto_led: true · recommended_led_name: "white_dim"' }
          ]
        }
      ],
      chainNote: "低风险调节在既有授权范围内自动完成，不进入人工接单流程。"
    },
    {
      id: "EV-20260918-0004",
      unit: "3-3-501",
      terminal: "ZW-3-3-501",
      grade: "notice",
      gradeText: "普通提示",
      summary: "接近状态触发（proximity_near: true），红灯提示已点亮",
      deviceState: "终端在线 · 红灯提示已点亮",
      need: "仅提示，无需人工介入",
      time: "09:31",
      states: { generated: true, notUploaded: true },
      acceptedBy: "系统 · 本地处置",
      upgraded: false,
      upgradeNote: "",
      chain: [
        {
          name: "Round 1 · 判据读取",
          ms: 210,
          tools: [
            { name: "diagnose_environment", ms: 10, ok: true,
              fields: 'proximity_near: true · proximity_cm: 9.4 · red_alert_enabled: true' }
          ]
        }
      ],
      chainNote: "接近判定以 proximity_near 布尔字段为准，不由读数换算。"
    }
  ],

  /* ---------- 终端清单（展示逐通道质量门控） ---------- */
  terminals: {
    total: 14,
    shownNote: "共 14 台终端；本页显示全部异常终端与抽样正常终端 7 台",
    rows: [
      { id: "ZW-3-1-105", unit: "3-1-105", online: false, reportedAgoMin: null,
        conclusion: "数据中断", level: "na", quality: "链路不可达",
        ch: { temp: false, light: false, air: false },
        note: "本地缓存 1 条事件，网络恢复后自动补发" },
      { id: "ZW-3-1-202", unit: "3-1-202", online: true, reportedAgoMin: 41,
        conclusion: "空气质量数据不可用", level: "na", quality: "空气质量通道降级",
        ch: { temp: true, light: true, air: false },
        note: 'sgp30_quality: "IO_ERROR" · sgp30_usable: false · 温湿度与光照判断照常' },
      { id: "ZW-3-2-401", unit: "3-2-401", online: true, reportedAgoMin: 2,
        conclusion: "偏热", level: "warn", quality: "三路数据可用",
        ch: { temp: true, light: true, air: true },
        note: 'comfort: "hot" · 空调场景已下发（sent: true）· 待回落到正常区间' },
      { id: "ZW-3-3-501", unit: "3-3-501", online: true, reportedAgoMin: 1,
        conclusion: "接近触发（红灯提示）", level: "warn", quality: "三路数据可用",
        ch: { temp: true, light: true, air: true },
        note: "proximity_near: true · red_alert_enabled: true" },
      { id: "ZW-3-3-108", unit: "3-3-108", online: true, reportedAgoMin: 12,
        conclusion: "偏干", level: "warn", quality: "三路数据可用",
        ch: { temp: true, light: true, air: true },
        note: 'comfort: "dry" · 仅提示，未触发自动调节' },
      { id: "ZW-3-2-105", unit: "3-2-105", online: true, reportedAgoMin: 5,
        conclusion: "光照不足（已自动调节）", level: "ok", quality: "三路数据可用",
        ch: { temp: true, light: true, air: true },
        note: 'light_level: "dim" · auto_led: true · 低风险调节在授权范围内完成' },
      { id: "ZW-3-3-202", unit: "3-3-202", online: true, reportedAgoMin: 7,
        conclusion: "舒适", level: "ok", quality: "三路数据可用",
        ch: { temp: true, light: true, air: true },
        note: "—" }
    ]
  },

  /* ---------- 家属视角 ---------- */
  family: {
    role: "家属（已确认）",
    watchedUnit: "3-1-202",
    watchedTerminal: "ZW-3-1-202",
    relation: "已绑定 · 已授权接收事件摘要",
    notifyChannel: "站内推送 + 短信",
    receiveSummaryOnly: "仅接收事件摘要与处理状态，不接收原始环境数据流",
    notifications: [
      { time: "今天 13:48", text: "空气质量数据不可用（通信异常），已降级运行 41 分钟", state: "已下发 · 待响应" },
      { time: "昨天 14:02", text: "已确认空气质量通道通信异常，登记待检修", state: "已处理" },
      { time: "09-16 09:14", text: "室温持续偏高 20 分钟，本地调节未完成，需家属确认", state: "已处理" }
    ]
  },

  /* ---------- 处理记录（已关闭并归档） ---------- */
  records: [
    {
      id: "EV-20260917-0041",
      unit: "3-2-401",
      grade: "community",
      gradeText: "需要社区介入",
      result: "已更换空调遥控电池并重新学习红外场景，回读校验通过",
      handler: "社区网格员 G-07",
      handlerKind: "社区",
      responseMin: 12,
      handleMin: 24,
      totalMin: 36,
      archivedAt: "09-17 16:08"
    },
    {
      id: "EV-20260917-0038",
      unit: "3-1-202",
      grade: "family",
      gradeText: "需要家属关注",
      result: "确认空气质量通道通信异常，已登记待检修；期间温湿度与光照判断照常",
      handler: "家属（已确认）",
      handlerKind: "家属",
      responseMin: 6,
      handleMin: 9,
      totalMin: 15,
      archivedAt: "09-17 14:02"
    },
    {
      id: "EV-20260917-0035",
      unit: "3-2-105",
      grade: "local",
      gradeText: "本地自动处理",
      result: "本地闭环处置完成（auto_led: true），无需人工介入",
      handler: "系统 · 本地处置",
      handlerKind: "系统",
      responseMin: 0,
      handleMin: 0,
      totalMin: 0,
      archivedAt: "09-17 11:05"
    }
  ],

  /* 一条完整闭环记录（含六步时间戳） */
  recordDetail: {
    id: "EV-20260917-0031",
    unit: "3-1-202",
    grade: "family",
    gradeText: "需要家属关注",
    summary: "室温偏高持续 20 分钟，本地调节未完成，转家属处理",
    handler: "家属（已确认）",
    trail: [
      { t: "09:14", s: "发现", note: "终端上报：室温持续偏离（comfort: \"hot\"）达 20 分钟" },
      { t: "09:14", s: "通知", note: "站内推送 + 短信至家属与社区值班；事件摘要不含原始环境数据流" },
      { t: "09:19", s: "接单", note: "家属在网页确认接单（响应 5 分钟）" },
      { t: "09:31", s: "处理", note: "上门确认空调实际响应，室温开始回落" },
      { t: "09:47", s: "关闭", note: "环境读数回到正常区间，事件关闭" },
      { t: "09:47", s: "归档", note: "处置结果与六步时间戳写入历史记录，可回溯" }
    ],
    stats: { responseMin: 5, handleMin: 28, totalMin: 33 }
  }
};
