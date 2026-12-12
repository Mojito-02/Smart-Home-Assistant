/* 知微智居 · 社区服务端 —— 三个页面共用的渲染逻辑（无依赖、无构建）
 *
 * 接口：window.ZW.renderIndex / renderEvents / renderRecords，均接收一个宿主元素。
 *   —— 纯函数式接口，浏览器里直接调用；也能被 render.js 在无浏览器环境下真实执行，
 *      用于自检（能抓到语法与运行时错误，而不是只做文本匹配）。
 *
 * 数据源永远是 window.ZW_STATE（见 data.js）。
 * 接真实上行时：把 data.js 换成订阅 message_bus / mqtt_channel 的适配层即可，本文件不动。
 */

(function () {
  var S = window.ZW_STATE;

  /* 每次渲染前从 store 取最新状态（store.js 在 app.js 之前加载） */
  function sync() { S = window.ZW.store.state(); }

  /* 当前操作人：一律角色 + 工号，不出现个人姓名 */
  var ACTOR_COMMUNITY = "社区网格员 G-07";

  /* ================= 工具 ================= */

  function esc(s) {
    return String(s == null ? "" : s)
      .replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;");
  }

  function fmtSec(sec) {
    if (!sec) return "0 秒";
    var m = Math.floor(sec / 60), s = sec % 60;
    return m ? m + " 分 " + s + " 秒" : s + " 秒";
  }

  function fmtMin(min) { return min ? min + " 分" : "即刻"; }

  function fmtMs(ms) { return ms >= 1000 ? (ms / 1000).toFixed(1) + " s" : ms + " ms"; }

  var GRADE_CLASS = { community: "community", family: "family", local: "local", notice: "notice" };

  /* 三态：投递可靠性分层可观测。本地闭环的事件未上行，不套用三态。 */
  function statesHtml(st) {
    if (st.notUploaded) {
      return '<span class="s">本地闭环 · 未上行</span>';
    }
    function one(done, label) {
      return '<span class="s ' + (done ? "done" : "now") + '">' +
        '<span class="s-mark">' + (done ? "✓" : "○") + "</span>" + label + "</span>";
    }
    return one(st.generated, "已生成") + one(st.delivered, "已送达") + one(st.accepted, "已接单");
  }

  function metric(label, value, sub, cls) {
    return '<div class="metric"><div class="metric-label">' + esc(label) + "</div>" +
      '<div class="metric-value' + (cls === "danger" ? " danger" : "") + '">' + value + "</div>" +
      (sub ? '<div class="metric-foot">' + esc(sub) + "</div>" : "") +
    "</div>";
  }

  /* ================= 外壳 ================= */

  function shell(active) {
    var nav = [["index.html", "总览"], ["events.html", "事件"], ["records.html", "处理记录"],
               ["devices.html", "设备与终端"], ["family.html", "家属视角"]]
      .map(function (n) {
        return '<a href="' + n[0] + '"' + (n[0] === active ? ' class="on"' : "") + ">" + n[1] + "</a>";
      }).join("");

    return '<div class="topbar">' +
      '<div class="brand">' +
        '<div class="brand-mark">智</div>' +
        '<div><div class="brand-name">知微智居 · 社区服务端</div>' +
        '<div class="brand-sub">面向家属与社区服务人员</div></div>' +
      "</div>" +
      '<nav class="nav">' + nav + "</nav>" +
      '<div class="topbar-right">' +
        '<span class="site">' + esc(S.meta.site) + "</span>" +
        '<span class="clock">数据时点 ' + esc(S.meta.updatedAt) + "</span>" +
        '<span class="badge-demo">演示数据</span>' +
        '<button class="btn tiny" data-act="reset" title="重置演示数据" aria-label="重置演示数据"></button>' +
      "</div></div>";
  }

  function foot() {
    return '<div class="foot">' +
      "<div><b>隐私与数据边界：</b>终端仅在本地完成采集、质量判断、融合决策与红外控制；" +
      "异常持续、设备执行失败或超出终端处理能力时，仅上行必要的事件摘要与处理状态，" +
      "<b>不上传原始环境数据流</b>。环境数值为最近一次摘要抽样，非连续数据流。</div>" +
      "<div><b>本页不展示的内容：</b>不含老人个人档案与身份信息（不采集身份证号、病史、用药等）；" +
      "处置人一律以角色 + 工号表示，不记录个人姓名。</div>" +
      "<div><b>数据说明：</b>本页为项目原型演示，页面内终端、住户、事件与统计数据均为演示数据，" +
      "不代表任何真实住户或真实运营指标；字段名与设备侧工具返回一致" +
      "（<code>diagnose_environment</code> / <code>aircon_control</code>）。</div>" +
      "</div>";
  }

  /* ================= 环境摘要面板 ================= */

  function envPanel(e) {
    var items = e.items.map(function (i) {
      return '<div class="env-item ' + i.level + '">' +
        '<div class="k">' + esc(i.k) + "</div>" +
        '<div class="c">' + esc(i.c) + "</div>" +
        '<div class="v">' + esc(i.v) + "</div>" +
      "</div>";
    }).join("");

    return '<div class="panel">' +
      '<div class="env-head">' +
        '<span class="env-conclusion">' + esc(e.unit) + " · " + esc(e.conclusion) + "</span>" +
        '<span class="env-meta">终端在线 · 最近上报 ' + e.reportedAgoMin + " 分钟前</span>" +
        '<span class="env-meta" style="margin-left:auto">' + esc(e.qualityLine) + "</span>" +
      "</div>" +
      '<div class="env-items">' + items + "</div>" +
      (e.degradeNote ? '<div class="env-degrade">' + esc(e.degradeNote) + "</div>" : "") +
      '<div class="env-foot">最近一次抽样字段 · ' + esc(e.fields) + "</div>" +
    "</div>";
  }

  /* ================= 事件行 ================= */

  function eventRow(ev) {
    return '<div class="row ev-row">' +
      '<span><span class="tag ' + GRADE_CLASS[ev.grade] + '">' + esc(ev.gradeText) + "</span>" +
        (ev.upgraded ? ' <span class="tag flag-upgrade">已超时提升</span>' : "") + "</span>" +
      '<span class="unit">' + esc(ev.unit) + "</span>" +
      '<span><span class="ev-summary">' + esc(ev.summary) + "</span>" +
        '<span class="ev-need">处理需求：' + esc(ev.need) + "</span></span>" +
      '<span class="states">' + statesHtml(ev.states) + "</span>" +
      '<span class="dev">' + escortOnline(ev) + "</span>" +
      '<span class="time">' + esc(ev.time) + "</span>" +
    "</div>";
  }

  function escortOnline(ev) {
    return ev.deviceState.indexOf("离线") >= 0
      ? '<span class="dot off"></span>离线'
      : '<span class="dot on"></span>在线';
  }

  var EV_HEAD = '<div class="row head ev-row"><span>等级</span><span>户号</span>' +
    "<span>事件摘要 / 处理需求</span><span>投递状态</span><span>设备状态</span>" +
    '<span class="time">时间</span></div>';

  /* ================= 事件详情 ================= */

  function detailPanel(ev) {
    var six = ["发现", "通知", "接单", "处理", "关闭", "归档"];
    var stage = ev.states.notUploaded ? 2 : (ev.states.accepted ? 3 : 2);
    var at = ev.states.notUploaded ? "本地闭环" : (ev.states.accepted ? ev.time : "—");
    var times = { 发现: ev.time, 通知: ev.time, 接单: at, 处理: "—", 关闭: "—", 归档: "—" };

    var steps = six.map(function (name, i) {
      var cls = i < stage ? "done" : (i === stage ? "now" : "");
      return '<div class="step ' + cls + '"><div class="step-bar"></div>' +
        '<div class="step-name">' + name + "</div>" +
        '<div class="step-time">' + times[name] + "</div></div>";
    }).join("");

    var chain = ev.chain.map(function (r) {
      var tools = r.tools.map(function (t) {
        return '<div class="chain-tool">' +
          '<span class="mark">' + (t.ok ? "✓" : "!") + "</span>" +
          '<span class="name">' + esc(t.name) + "</span>" +
          '<span class="fields">' + esc(t.fields) + "</span>" +
          '<span class="ms">' + t.ms + " ms</span>" +
        "</div>";
      }).join("");
      return '<div class="chain-round">' +
        '<div class="chain-round-head"><span class="round-name">' + esc(r.name) + "</span>" +
          '<span class="round-ms">' + fmtMs(r.ms) + "</span></div>" + tools + "</div>";
    }).join("");

    var st = ev.states;
    var id = ' data-id="' + esc(ev.id) + '"';
    var me = ' data-by="' + esc(ACTOR_COMMUNITY) + '"';
    var actions;
    if (ev.closed) {
      actions = '<button class="btn" disabled>已关闭并归档</button>' +
        '<span class="action-note">关闭于 ' + esc(ev.closedAt) + " · 处置结果已写入「处理记录」页</span>";
    } else if (!st.accepted) {
      actions = '<button class="btn primary" data-act="accept"' + id + me + ">确认接单</button>" +
        '<button class="btn" disabled>记录处理结果</button>' +
        '<button class="btn" disabled>关闭事件</button>' +
        '<span class="action-note">接单后即可记录处理结果（一条事件只允许一人接单）</span>';
    } else if (!ev.recorded) {
      actions = '<button class="btn" disabled>已接单 · ' + esc(ev.acceptedBy) + "</button>" +
        '<button class="btn primary" data-act="record"' + id + ">记录处理结果</button>" +
        '<button class="btn" disabled>关闭事件</button>' +
        '<span class="action-note">处置完成后记录结果，再关闭事件</span>';
    } else {
      actions = '<button class="btn" disabled>已接单 · ' + esc(ev.acceptedBy) + "</button>" +
        '<button class="btn" data-act="record"' + id + ">修改处理结果</button>" +
        '<button class="btn primary" data-act="close"' + id + ">关闭事件</button>" +
        '<span class="action-note">关闭后事件移出待处置队列并归档，可在「处理记录」页回溯</span>';
    }

    var logHtml = (ev.log && ev.log.length)
      ? '<div><div class="block-title">操作留痕 · 每次处置自动记录，可回溯</div>' +
          '<div class="trail">' + ev.log.map(function (l) {
            return '<div class="trail-row"><span class="t">' + esc(l.t) + "</span>" +
              '<span class="s">' + esc(l.action) + "</span><span>" + esc(l.note) + "</span></div>";
          }).join("") + "</div></div>"
      : "";

    return '<div class="section"><div class="panel detail">' +
      '<div class="detail-head">' +
        '<span class="section-title">处置轨迹</span>' +
        '<span class="tag ' + GRADE_CLASS[ev.grade] + '">' + esc(ev.gradeText) + "</span>" +
        '<span class="detail-id">' + esc(ev.id) + " · " + esc(ev.unit) + " · " + esc(ev.terminal) + "</span>" +
        '<span class="env-meta" style="margin-left:auto">' +
          (ev.states.accepted ? "接单人： " + esc(ev.acceptedBy) : "尚未接单") + "</span>" +
      "</div>" +
      '<div class="detail-body">' +

        '<div><div class="block-title">事件摘要与字段</div>' +
          '<dl class="kv">' +
            "<dt>事件摘要</dt><dd>" + esc(ev.summary) + "</dd>" +
            "<dt>设备状态</dt><dd>" + esc(ev.deviceState) + "</dd>" +
            "<dt>处理需求</dt><dd>" + esc(ev.need) + "</dd>" +
            "<dt>投递状态</dt><dd><span class=\"states\">" + statesHtml(ev.states) + "</span></dd>" +
            (ev.upgradeNote ? "<dt>优先级</dt><dd>" + esc(ev.upgradeNote) + "</dd>" : "") +
          "</dl></div>" +

        '<div><div class="block-title">处置轨迹 · 发现 → 通知 → 接单 → 处理 → 关闭 → 归档</div>' +
          '<div class="steps">' + steps + "</div></div>" +

        '<div><div class="block-title">依据链 · 判据与动作的字段原文与耗时</div>' +
          '<div class="chain">' + chain + "</div>" +
          '<div class="chain-note">' + esc(ev.chainNote) + "</div></div>" +

        logHtml +

        '<div><div class="block-title">处置</div>' +
          '<div class="actions">' + actions + "</div></div>" +

      "</div></div></div>";
  }

  /* ================= 页1 总览 ================= */

  function renderIndex(root) {
    sync();
    var s = S.summary;
    var pending = window.ZW.store.pending();

    var metrics = '<div class="metrics c3">' +
      metric("在线终端", s.terminalsOnline + '<span class="unit">/ ' + s.terminalsTotal + "</span>") +
      metric("今日事件", s.eventsToday) +
      metric("待接单", pending.length, "已生成且尚未接单", "danger") +
      metric("平均响应时长", Math.floor(s.avgResponseSec / 60) + '<span class="unit">分</span>') +
      metric("消息送达率", s.deliveryRate + '<span class="unit">%</span>', "已送达服务端 / 已生成") +
      metric("事件处理完成率", s.completionRate + '<span class="unit">%</span>', "已关闭归档 / 已生成") +
    "</div>";

    var rows = pending.map(eventRow).join("");

    root.innerHTML = shell("index.html") +

      '<div class="section">' +
        '<div class="section-head"><span class="section-title">站点概览</span>' +
          '<span class="section-note">投递可靠性采用分层可观测口径：已生成 / 已送达服务端 / 已接单 三态分别统计，不用单一"已发送"代替</span></div>' +
        metrics +
      "</div>" +

      '<div class="section">' +
        '<div class="section-head"><span class="section-title">环境摘要</span>' +
          '<span class="section-note">仅上行环境结论与数据质量状态，不上传原始数据流；数值为最近一次抽样</span></div>' +
        '<div class="env-grid">' + envPanel(S.env) + envPanel(S.envDegraded) + "</div>" +
      "</div>" +

      '<div class="section">' +
        '<div class="section-head"><span class="section-title">待人工处置事件</span>' +
          '<span class="section-note">按异常等级降序 · 共 ' + pending.length + " 条；" +
          "普通提示与本地自动处理已在终端闭环，不进入人工队列</span></div>" +
        '<div class="panel"><div class="rows">' + EV_HEAD + rows + "</div></div>" +
      "</div>" +
      foot();
  }

  /* ================= 页2 事件 ================= */

  function renderEvents(root) {
    sync();
    var counts = { all: S.events.length, community: 0, family: 0, local: 0, notice: 0 };
    S.events.forEach(function (ev) { counts[ev.grade]++; });

    var chips =
      '<span class="tag" style="background:var(--brand-soft);color:var(--brand);border-color:#CFE0FA">全部 ' + counts.all + "</span>" +
      '<span class="tag plain">需要社区介入 ' + counts.community + "</span>" +
      '<span class="tag plain">需要家属关注 ' + counts.family + "</span>" +
      '<span class="tag plain">本地自动处理 ' + counts.local + "</span>" +
      '<span class="tag plain">普通提示 ' + counts.notice + "</span>";

    root.innerHTML = shell("events.html") +

      '<div class="section">' +
        '<div class="section-head"><span class="section-title">事件</span>' +
          '<span class="section-note">事件分级决定是否上行：需人工关注的才上行摘要；' +
          "本地自动处理与普通提示在终端闭环，不上行</span></div>" +
        '<div style="display:flex;gap:8px;flex-wrap:wrap;margin-bottom:12px">' + chips + "</div>" +
        '<div class="panel"><div class="rows">' + EV_HEAD +
          S.events.map(eventRow).join("") + "</div></div>" +
      "</div>" +

      detailPanel(S.events[0]) +
      foot();
  }

  /* ================= 页3 处理记录 ================= */

  function renderRecords(root) {
    sync();
    var s = S.summary, d = S.recordDetail;

    /* 本次演示中关闭的事件也并入归档列表——事件一关闭就出现在这里 */
    var fresh = window.ZW.store.closed().map(function (ev) {
      return {
        id: ev.id, unit: ev.unit, grade: ev.grade, gradeText: ev.gradeText,
        result: ev.result || "—",
        handler: ev.acceptedBy || S.family.role,
        totalMin: null,
        archivedAt: ev.archivedAt || ev.closedAt || "—"
      };
    });
    var all = fresh.concat(S.records);

    var rows = all.map(function (r) {
      return '<div class="row rec-row">' +
        '<span class="ev-id">' + esc(r.id) + "</span>" +
        '<span class="unit">' + esc(r.unit) + "</span>" +
        '<span><span class="tag ' + GRADE_CLASS[r.grade] + '" style="margin-right:8px">' +
          esc(r.gradeText) + "</span>" + esc(r.result) + "</span>" +
        '<span class="unit">' + esc(r.handler) + "</span>" +
        '<span class="time" style="text-align:left">' + esc(r.archivedAt) + "</span>" +
        '<span class="time">' + fmtMin(r.totalMin) + "</span>" +
      "</div>";
    }).join("");

    var trail = d.trail.map(function (t) {
      return '<div class="trail-row"><span class="t">' + esc(t.t) + "</span>" +
        '<span class="s">' + esc(t.s) + "</span><span>" + esc(t.note) + "</span></div>";
    }).join("");

    root.innerHTML = shell("records.html") +

      '<div class="section">' +
        '<div class="section-head"><span class="section-title">归档概览</span>' +
          '<span class="section-note">近 30 天 · 事件关闭后保留处置记录以支持回溯</span></div>' +
        '<div class="metrics c4">' +
          metric("已归档事件", 42, "近 30 天") +
          metric("平均响应时长", Math.floor(s.avgResponseSec / 60) + '<span class="unit">分</span>',
            "首次通知 → 接单") +
          metric("事件处理完成率", s.completionRate + '<span class="unit">%</span>', "已关闭归档 / 已生成") +
          metric("重复告警", "0", "按事件标识去重后") +
        "</div>" +
      "</div>" +

      '<div class="section">' +
        '<div class="section-head"><span class="section-title">已归档事件</span>' +
          '<span class="section-note">处置人一律以角色 + 工号表示，不记录个人姓名</span></div>' +
        '<div class="panel"><div class="rows">' +
          '<div class="row head rec-row"><span>事件编号</span><span>户号</span>' +
            "<span>处理结果</span><span>处置人</span>" +
            "<span>归档时间</span>" +
            '<span class="time">全程耗时</span></div>' +
          rows +
        "</div></div>" +
      "</div>" +

      '<div class="section"><div class="panel detail">' +
        '<div class="detail-head">' +
          '<span class="section-title">完整闭环记录</span>' +
          '<span class="tag ' + GRADE_CLASS[d.grade] + '">' + esc(d.gradeText) + "</span>" +
          '<span class="detail-id">' + esc(d.id) + " · " + esc(d.unit) + "</span>" +
        "</div>" +
        '<div class="detail-body">' +
          '<div><div class="block-title">事件摘要</div>' +
            '<dl class="kv">' +
              "<dt>事件摘要</dt><dd>" + esc(d.summary) + "</dd>" +
              "<dt>处置人</dt><dd>" + esc(d.handler) + "</dd>" +
            "</dl></div>" +
          '<div><div class="block-title">六步轨迹与时间戳</div>' +
            '<div class="trail">' + trail + "</div>" +
            '<div class="trail-stats">' +
              "<span>响应 " + d.stats.responseMin + " 分</span>" +
              "<span>处置 " + d.stats.handleMin + " 分</span>" +
              "<span>全程 " + d.stats.totalMin + " 分</span>" +
              "<span>处置人 · " + esc(d.handler) + "</span>" +
            "</div></div>" +
          '<div><div class="block-title">说明</div>' +
            '<div class="chain-note">事件关闭后，处置结果与六步时间戳一并写入历史记录；' +
            "家属与社区人员均可回溯，用于分析常见问题与服务响应效率。" +
            "仅上传必要摘要与处理状态，不上传原始环境数据流。</div></div>" +
        "</div></div></div>" +

      foot();
  }

  /* ================= 页4 设备与终端 ================= */

  function channelHtml(ok) {
    return ok
      ? '<span class="ch ok">✓</span>'
      : '<span class="ch na">!</span>';
  }

  function renderDevices(root) {
    sync();
    var t = S.terminals;
    /* 在线数一律取自总览口径，避免两页数字打架 */
    var online = S.summary.terminalsOnline;
    var offline = t.total - online;
    var degrade = t.rows.filter(function (r) {
      return r.online && (!r.ch.temp || !r.ch.light || !r.ch.air);
    }).length;

    var rows = t.rows.map(function (r) {
      return '<div class="row dev-row">' +
        '<span class="ev-id">' + esc(r.id) + "</span>" +
        '<span class="unit">' + esc(r.unit) + "</span>" +
        '<span class="dev">' + (r.online
          ? '<span class="dot on"></span>在线'
          : '<span class="dot off"></span>离线') + "</span>" +
        '<span class="time" style="text-align:left">' +
          (r.reportedAgoMin == null ? "—" : r.reportedAgoMin + " 分钟前") + "</span>" +
        '<span class="env-cell ' + r.level + '">' + esc(r.conclusion) + "</span>" +
        '<span class="unit">' + esc(r.quality) + "</span>" +
        '<span class="chan">' +
          channelHtml(r.ch.temp) +
          '<span class="ch-label">温湿度</span>' +
          channelHtml(r.ch.light) +
          '<span class="ch-label">光照接近</span>' +
          channelHtml(r.ch.air) +
          '<span class="ch-label">空气质量</span>' +
        "</span>" +
      "</div>";
    }).join("");

    var notes = t.rows.filter(function (r) { return r.note !== "—"; })
      .map(function (r) {
        return '<div class="trail-row"><span class="t">' + esc(r.unit) + "</span>" +
          '<span class="s">' + esc(r.conclusion) + "</span><span>" + esc(r.note) + "</span></div>";
      }).join("");

    root.innerHTML = shell("devices.html") +

      '<div class="section">' +
        '<div class="section-head"><span class="section-title">终端状态</span>' +
          '<span class="section-note">' + esc(t.shownNote) + "</span></div>" +
        '<div class="metrics c4">' +
          metric("在线终端", online + '<span class="unit">/ ' + t.total + "</span>") +
          metric("离线终端", offline, "本地缓存事件待补发", "danger") +
          metric("数据降级终端", degrade, "有通道不可用，其余通道照常") +
          metric("设备执行异常", 0, "红外发送成功率 100%") +
        "</div>" +
      "</div>" +

      '<div class="section">' +
        '<div class="section-head"><span class="section-title">逐通道质量状态</span>' +
          '<span class="section-note">每个采集通道独立记录成功位与质量状态；' +
          "某通道不可用时仅该通道降级，不牵连其余通道——这是本作品与" +
          "单一传感器固定阈值方案的关键区别</span></div>" +
        '<div class="panel"><div class="rows">' +
          '<div class="row head dev-row"><span>终端编号</span><span>户号</span><span>设备状态</span>' +
            "<span>最近上报</span><span>环境结论</span><span>质量状态</span>" +
            "<span>通道（✓ 可用 / ! 降级）</span></div>" +
          rows +
        "</div></div>" +
      "</div>" +

      '<div class="section">' +
        '<div class="section-head"><span class="section-title">终端备注</span>' +
          '<span class="section-note">均为设备侧工具返回的字段原文</span></div>' +
        '<div class="panel" style="padding:12px 16px"><div class="trail notes">' + notes + "</div></div>" +
      "</div>" +

      foot();
  }

  /* ================= 页5 家属视角 ================= */

  function familyActions(ev) {
    var by = ' data-by="' + esc(S.family.role) + '"';
    var id = ' data-id="' + esc(ev.id) + '"';
    var esc_ = '<button class="btn" data-act="escalate"' + id + by + ">转社区处理</button>";
    if (ev.closed) {
      return '<button class="btn" disabled>已关闭并归档</button>' +
        '<span class="action-note">关闭于 ' + esc(ev.closedAt) + "</span>";
    }
    if (!ev.states.accepted) {
      return '<button class="btn primary" data-act="accept"' + id + by + ">确认接单</button>" +
        '<button class="btn" disabled>记录处理结果</button>' + esc_ +
        '<span class="action-note">接单后即可记录处理结果；不便上门可转社区</span>';
    }
    if (!ev.recorded) {
      return '<button class="btn" disabled>已接单 · ' + esc(ev.acceptedBy) + "</button>" +
        '<button class="btn primary" data-act="record"' + id + ">记录处理结果</button>" + esc_ +
        '<span class="action-note">记录结果后可关闭事件</span>';
    }
    return '<button class="btn" disabled>已接单 · ' + esc(ev.acceptedBy) + "</button>" +
      '<button class="btn" data-act="record"' + id + ">修改处理结果</button>" +
      '<button class="btn primary" data-act="close"' + id + ">关闭事件</button>" + esc_ +
      '<span class="action-note">关闭后归档到「处理记录」页</span>';
  }

  function renderFamily(root) {
    sync();
    var f = S.family;
    var mine = S.events.filter(function (ev) {
      return ev.grade === "family" && !ev.closed;
    });

    var notify = f.notifications.map(function (n) {
      return '<div class="row notify-row">' +
        '<span class="time" style="text-align:left">' + esc(n.time) + "</span>" +
        "<span>" + esc(n.text) + "</span>" +
        '<span class="unit">' + esc(f.notifyChannel) + "</span>" +
        '<span><span class="tag ' + (n.state.indexOf("已处理") < 0 ? "family" : "plain") + '">' +
          esc(n.state) + "</span></span>" +
      "</div>";
    }).join("");

    var todo = mine.map(function (ev) {
      var accepted = ev.states.accepted;
      return '<div class="panel" style="padding:14px 16px;margin-top:12px">' +
        '<div style="display:flex;align-items:center;gap:10px;flex-wrap:wrap">' +
          '<span class="tag ' + GRADE_CLASS[ev.grade] + '">' + esc(ev.gradeText) + "</span>" +
          '<span class="ev-id">' + esc(ev.id) + " · " + esc(ev.unit) + "</span>" +
          '<span class="time" style="margin-left:auto">' + esc(ev.time) + "</span>" +
        "</div>" +
        '<dl class="kv" style="margin-top:10px">' +
          "<dt>事件摘要</dt><dd>" + esc(ev.summary) + "</dd>" +
          "<dt>设备状态</dt><dd>" + esc(ev.deviceState) + "</dd>" +
          "<dt>处理需求</dt><dd>" + esc(ev.need) + "</dd>" +
          "<dt>投递状态</dt><dd><span class=\"states\">" + statesHtml(ev.states) + "</span></dd>" +
        "</dl>" +
        '<div class="actions" style="margin-top:12px">' + familyActions(ev) + "</div>" +
      "</div>";
    }).join("");

    root.innerHTML = shell("family.html") +

      '<div class="section">' +
        '<div class="section-head"><span class="section-title">我的关注</span>' +
          '<span class="section-note">当前身份：' + esc(f.role) + "</span></div>" +
        '<div class="panel" style="padding:14px 16px">' +
          '<dl class="kv">' +
            "<dt>绑定住户</dt><dd>" + esc(f.watchedUnit) + " · " + esc(f.watchedTerminal) + "</dd>" +
            "<dt>授权范围</dt><dd>" + esc(f.relation) + "</dd>" +
            "<dt>通知方式</dt><dd>" + esc(f.notifyChannel) + "</dd>" +
            "<dt>数据边界</dt><dd>" + esc(f.receiveSummaryOnly) + "</dd>" +
          "</dl>" +
        "</div>" +
      "</div>" +

      '<div class="section">' +
        '<div class="section-head"><span class="section-title">需要我处理</span>' +
          '<span class="section-note">共 ' + mine.length + " 条 · 家属与社区均可接单，先接单者负责到底</span></div>" +
        todo +
      "</div>" +

      '<div class="section">' +
        '<div class="section-head"><span class="section-title">通知记录</span>' +
          '<span class="section-note">「通知」这一环节的实际发送痕迹，可回溯</span></div>' +
        '<div class="panel"><div class="rows">' +
          '<div class="row head notify-row"><span>时间</span><span>通知内容</span>' +
            "<span>方式</span><span>状态</span></div>" +
          notify +
        "</div></div>" +
      "</div>" +

      foot();
  }

  /* ================= 导出与引导 ================= */

  window.ZW = window.ZW || {};
  window.ZW.renderIndex = renderIndex;
  window.ZW.renderEvents = renderEvents;
  window.ZW.renderRecords = renderRecords;
  window.ZW.renderDevices = renderDevices;
  window.ZW.renderFamily = renderFamily;

  var PAGE = {
    index: renderIndex,
    events: renderEvents,
    records: renderRecords,
    devices: renderDevices,
    family: renderFamily
  };

  /* ---------- 动作委派：全页只绑一次，重渲染后依然有效 ---------- */
  function currentKey() {
    var b = document.body;
    return (b && b.getAttribute) ? b.getAttribute("data-page") : null;
  }

  function rerender() {
    var host = document.getElementById("app");
    var k = currentKey();
    if (k && PAGE[k] && host) PAGE[k](host);
  }

  function onAction(e) {
    var el = e.target;
    while (el && el.getAttribute && !el.getAttribute("data-act")) {
      el = el.parentNode;
    }
    if (!el || !el.getAttribute) return;
    var act = el.getAttribute("data-act");
    var id = el.getAttribute("data-id");
    var by = el.getAttribute("data-by");

    if (act === "reset") { window.ZW.store.reset(); rerender(); return; }
    if (!id) return;

    if (act === "accept") {
      window.ZW.store.accept(id, by || ACTOR_COMMUNITY);
    } else if (act === "record") {
      var t = window.prompt ? window.prompt("请填写处理结果：", "") : "";
      if (t === null || !t.trim()) return;    /* 取消或留空，不做任何变更 */
      window.ZW.store.record(id, t);
    } else if (act === "close") {
      window.ZW.store.close(id);
    } else if (act === "escalate") {
      window.ZW.store.escalate(id, by || ACTOR_COMMUNITY);
    }

    rerender();
  }

  /* ---------- 引导 ---------- */
  var body = typeof document !== "undefined" && document.body;
  if (body && body.getAttribute && window.ZW.store) {
    window.ZW.store.init();
    var host = document.getElementById("app");
    var key = currentKey();
    if (key && PAGE[key] && host) PAGE[key](host);
    document.addEventListener("click", onAction);
  }
})();
