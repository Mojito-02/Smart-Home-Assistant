/* 知微智居 · 社区服务端 —— 状态与动作层
 *
 * 职责：持有当前状态、执行四个处置动作、写操作留痕、持久化到 localStorage。
 * 渲染一律由 app.js 负责；本文件不碰 DOM。
 *
 * 红线（不要改回去）：
 *   1. 这里只操作「社区端工作流」——接单 / 记录处理结果 / 关闭 / 转社区。
 *      设备动作（下发红外、开空调、调灯）永远只来自设备返回字段，不在这里模拟。
 *   2. 通知类动作的反馈只能说「已下发」，不能说「已响应」——心跳 ≠ 完成。
 *
 * 接真实后端时：把 accept/record/close/escalate 换成调用服务端接口即可，
 * 页面层无需改动。
 */

(function () {
  var KEY = "zw-community-proto-v1";
  var base = null;
  var S = null;

  function clone(o) { return JSON.parse(JSON.stringify(o)); }

  function hasLS() {
    try { return typeof localStorage !== "undefined" && !!localStorage; }
    catch (e) { return false; }
  }

  function loadSaved() {
    if (!hasLS()) return null;
    try {
      var raw = localStorage.getItem(KEY);
      if (!raw) return null;
      var o = JSON.parse(raw);
      return (o && o.events) ? o : null;
    } catch (e) { return null; }
  }

  function save() {
    if (!hasLS()) return;
    try { localStorage.setItem(KEY, JSON.stringify(S)); } catch (e) {}
  }

  function pad(n) { return n < 10 ? "0" + n : "" + n; }
  function hhmm(d) { return pad(d.getHours()) + ":" + pad(d.getMinutes()); }
  function stamp(d) {
    return pad(d.getMonth() + 1) + "-" + pad(d.getDate()) + " " + hhmm(d);
  }

  function find(id) {
    for (var i = 0; i < S.events.length; i++) {
      if (S.events[i].id === id) return S.events[i];
    }
    return null;
  }

  function mark(ev, action, note) {
    ev.log = ev.log || [];
    var d = new Date();
    ev.log.push({ t: hhmm(d), action: action, note: note, ts: +d });
  }

  var store = {
    init: function () {
      base = clone(window.ZW_STATE);
      S = loadSaved() || clone(base);
      return S;
    },
    state: function () { return S; },
    hhmm: hhmm,
    stamp: stamp,

    reset: function () {
      S = clone(base);
      save();
      return S;
    },

    /* 是否「待人工处置」：已生成、未接单、未关闭、且确实已上行 */
    pending: function () {
      return S.events.filter(function (ev) {
        return !ev.states.notUploaded && !ev.states.accepted && !ev.closed;
      });
    },

    closed: function () {
      return S.events.filter(function (ev) { return !!ev.closed; });
    },

    /* ---------- 动作 ---------- */

    accept: function (id, by) {
      var ev = find(id);
      if (!ev) return fail("未找到该事件");
      if (ev.states.notUploaded) return fail("本地闭环事件不进入人工接单流程");
      if (ev.states.accepted) return fail("该事件已由「" + ev.acceptedBy + "」接单，拒绝重复接单");
      ev.states.accepted = true;
      ev.acceptedBy = by;
      ev.acceptedAt = stamp(new Date());
      mark(ev, "确认接单", by);
      save();
      return ok("已接单 · 责任人：" + by);
    },

    record: function (id, text) {
      var ev = find(id);
      if (!ev) return fail("未找到该事件");
      if (!ev.states.accepted) return fail("请先确认接单，再记录处理结果");
      var t = (text || "").trim();
      if (!t) return fail("处理结果不能为空");
      ev.result = t;
      ev.recorded = true;
      ev.recordedAt = stamp(new Date());
      mark(ev, "记录处理结果", t);
      save();
      return ok("处理结果已记录");
    },

    close: function (id) {
      var ev = find(id);
      if (!ev) return fail("未找到该事件");
      if (!ev.recorded) return fail("请先记录处理结果，再关闭事件");
      if (ev.closed) return fail("该事件已关闭");
      ev.closed = true;
      ev.closedAt = stamp(new Date());
      ev.archivedAt = ev.closedAt;
      mark(ev, "关闭事件", "环境恢复，处置结果与时间戳写入归档");
      save();
      return ok("事件已关闭并归档");
    },

    escalate: function (id, by) {
      var ev = find(id);
      if (!ev) return fail("未找到该事件");
      if (ev.grade === "community") return fail("该事件已是「需要社区介入」");
      ev.grade = "community";
      ev.gradeText = "需要社区介入";
      ev.escalatedBy = by;
      ev.escalatedAt = stamp(new Date());
      /* 通知记录：状态里保留「已下发」口径——只说下发，不说响应 */
      S.family.notifications.unshift({
        time: "今天 " + hhmm(new Date()),
        text: "已转社区处理：" + ev.summary,
        state: "已下发 · 待响应"
      });
      S.family.notifications = S.family.notifications.slice(0, 6);
      mark(ev, "转社区处理", "通知已下发至社区值班");
      save();
      return ok("通知已下发至社区值班");
    }
  };

  function ok(msg) { return { ok: true, msg: msg }; }
  function fail(msg) { return { ok: false, msg: msg }; }

  window.ZW = window.ZW || {};
  window.ZW.store = store;
})();
