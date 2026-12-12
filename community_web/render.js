/* 在无浏览器环境下真实执行 data.js + app.js，把三个页面的渲染结果输出为 JSON。
 * 供 check.py 做覆盖度与红线检查；同时能抓到 JS 语法/运行时错误。
 */
const fs = require("fs");
const path = require("path");
const vm = require("vm");

const here = __dirname;
const host = { innerHTML: "" };
const sandbox = { console: console, document: { getElementById: () => host } };
sandbox.window = sandbox;
sandbox.globalThis = sandbox;
vm.createContext(sandbox);

for (const f of ["data.js", "store.js", "app.js"]) {
  vm.runInContext(fs.readFileSync(path.join(here, f), "utf8"), sandbox, { filename: f });
}

if (!sandbox.ZW || !sandbox.ZW.store) {
  throw new Error("store.js 未导出 window.ZW.store");
}
sandbox.ZW.store.init();

const MAP = {
  "index.html": "renderIndex",
  "events.html": "renderEvents",
  "records.html": "renderRecords",
  "devices.html": "renderDevices",
  "family.html": "renderFamily"
};

const out = {};
for (const file of Object.keys(MAP)) {
  const fn = MAP[file];
  if (!sandbox.ZW || typeof sandbox.ZW[fn] !== "function") {
    throw new Error("app.js 未导出渲染函数 " + fn);
  }
  host.innerHTML = "";
  sandbox.ZW[fn](host);
  if (!host.innerHTML) throw new Error(fn + " 渲染结果为空");
  out[file] = host.innerHTML;
}

process.stdout.write(JSON.stringify(out));
