/* 动作层测试：在 Node VM 里真实执行 data.js + store.js + app.js，
 * 逐步跑完整条处置流程并断言状态与渲染结果。
 *
 * 跑：node test_actions.js     全部通过输出 OK，任一断言失败即非零退出。
 */

const fs = require("fs");
const path = require("path");
const vm = require("vm");
const assert = require("assert");

const here = __dirname;

function boot() {
  const host = { innerHTML: "" };
  const sandbox = { console: console, document: { getElementById: () => host } };
  sandbox.window = sandbox;
  sandbox.globalThis = sandbox;
  vm.createContext(sandbox);
  for (const f of ["data.js", "store.js", "app.js"]) {
    vm.runInContext(fs.readFileSync(path.join(here, f), "utf8"), sandbox, { filename: f });
  }
  sandbox.ZW.store.init();
  return { sb: sandbox, host };
}

function render(sb, host, fn) {
  host.innerHTML = "";
  sb.ZW[fn](host);
  return host.innerHTML;
}

const { sb, host } = boot();
const store = sb.ZW.store;
const IDs = { A: "EV-20260918-0042", B: "EV-20260918-0038", C: "EV-20260918-0019" };
const ME = "社区网格员 G-07";
const FAM = "家属（已确认）";

/* 1. 初始状态 */
assert.strictEqual(store.pending().length, 3, "初始待接单应为 3");
assert.strictEqual(store.closed().length, 0, "初始归档应为 0");
console.log("1 初始：待接单 3 / 已归档 0  ✓");

/* 2. 未接单不得记录结果 */
assert.strictEqual(store.record(IDs.C, "先斩后奏").ok, false, "未接单不应允许记录结果");
console.log("2 未接单 → 记录结果被拒  ✓");

/* 3. 未记录结果不得关闭 */
assert.strictEqual(store.close(IDs.C).ok, false, "未记录结果不应允许关闭");
console.log("3 未记录结果 → 关闭被拒  ✓");

/* 4. 接单 */
assert.strictEqual(store.accept(IDs.A, ME).ok, true, "接单应成功");
assert.strictEqual(store.pending().length, 2, "接单后待接单应为 2");
assert.strictEqual(store.closed().length, 0);
let idx = render(sb, host, "renderIndex");
assert.ok(idx.indexOf("已接单") >= 0, "总览应出现“已接单”");
assert.ok(idx.indexOf("在线终端") >= 0);
console.log("4 接单 → 待接单 3→2  ✓");

/* 5. 重复接单被拒 */
assert.strictEqual(store.accept(IDs.A, FAM).ok, false, "重复接单应被拒");
console.log("5 重复接单被拒  ✓");

/* 6. 记录处理结果 */
assert.strictEqual(store.record(IDs.A, "上门确认空调已响应，室温回落").ok, true);
assert.strictEqual(store.state().events.find(e => e.id === IDs.A).recorded, true);
console.log("6 记录处理结果  ✓");

/* 7. 关闭并归档 */
assert.strictEqual(store.close(IDs.A).ok, true, "关闭应成功");
assert.strictEqual(store.closed().length, 1, "归档应为 1");
assert.strictEqual(store.pending().length, 2, "关闭后待接单应为 2（0038、0019 均未接单）");
const rec = render(sb, host, "renderRecords");
assert.ok(rec.indexOf(IDs.A) >= 0, "归档页应出现该事件编号");
assert.ok(rec.indexOf("上门确认空调已响应") >= 0, "归档页应出现处理结果");
const ev = render(sb, host, "renderEvents");
assert.ok(ev.indexOf("操作留痕") >= 0, "事件详情应出现操作留痕");
assert.ok(ev.indexOf("已关闭并归档") >= 0, "事件详情应显示已关闭");
console.log("7 关闭 → 出现在归档页 + 操作留痕生成  ✓");

/* 8. 转社区 */
assert.strictEqual(store.escalate(IDs.B, FAM).ok, true);
const b = store.state().events.find(e => e.id === IDs.B);
assert.strictEqual(b.grade, "community");
assert.strictEqual(b.gradeText, "需要社区介入");
assert.ok(store.state().family.notifications[0].text.indexOf("已转社区处理") >= 0, "应写入通知记录");
assert.ok(store.escalate(IDs.B, FAM).ok === false, "重复转社区应被拒");
const fam = render(sb, host, "renderFamily");
assert.ok(fam.indexOf(IDs.B) < 0, "转社区后应从家属待办中移除");
console.log("8 转社区 → 等级升级 + 通知记录 + 移出家属待办  ✓");

/* 9. 家属视角可自行接单 */
assert.strictEqual(store.accept(IDs.C, FAM).ok, true);
assert.strictEqual(store.state().events.find(e => e.id === IDs.C).acceptedBy, FAM);
console.log("9 家属可接单（多角色）  ✓");

/* 10. 重置 */
store.reset();
assert.strictEqual(store.pending().length, 3, "重置后待接单应回到 3");
assert.strictEqual(store.closed().length, 0, "重置后归档应回到 0");
assert.strictEqual(store.state().events.find(e => e.id === IDs.A).states.accepted, false);
assert.strictEqual(store.state().events.find(e => e.id === IDs.B).grade, "family");
console.log("10 重置 → 回到初始状态  ✓");

console.log("\nOK 全部通过");
