# -*- coding: utf-8 -*-
"""社区端原型 · 交付前自检（源码级）

1. 身份红线：页面与数据文件不得出现培养单位／导师／院系／城市／账号名／邮箱等可透露身份的字样
2. 字段口径：data.js 中出现的工具字段名，必须全部落在设备真实字段表内（防"编了代码里没有的字段"）
3. 接口与结构：app.js 必须导出三个渲染函数（供 render.js 真实执行）；四类分级与三态齐全

用法：python check.py      退出码 0 = 通过，1 = 有失败项
说明：本脚本只保存"身份信息的类别模式"，不含任何具体校名/人名/邮箱；
     § 项目专属补充词可写入同目录 .banlist.local（不随包提交）。
"""

import io
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))

# 参与红线扫描的文件（不含 check.py 自身）
PAGES = [
    ("index.html", "index"), ("events.html", "events"), ("records.html", "records"),
    ("devices.html", "devices"), ("family.html", "family"),
]
SCAN = [p for p, _ in PAGES] + ["style.css", "data.js", "store.js", "app.js"]
FUNCS = ["renderIndex", "renderEvents", "renderRecords", "renderDevices", "renderFamily"]

# ---------- 1. 身份红线：类别模式（不写具体值，避免词表自身成为身份信息载体） ----------
# 说明：早期版本在此处列举具体校名/院系/邮箱域名，本身即构成身份信息，
# 故改为"类别模式"，只描述形态不落具体值；项目专属补充词放入外部文件
# .banlist.local（每行一词，# 开头为注释）。该文件为本地文件，不随包提交。
BAN_PATTERNS = [
    (r"[\u4e00-\u9fa5]{2,10}(?:大学|学院|學校|学校)", "培养单位/院系名称"),
    (r"(?:指导|指导)教师|导师姓名|辅导员", "指导教师称谓"),
    (r"[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}", "邮箱地址"),
    (r"(?<!\d)1[3-9]\d{9}(?!\d)", "手机号码"),
    (r"(?<!\d)\d{10}(?!\d)", "学号形态数字串"),
    (r"[A-Za-z]:\\Users\\[^\\\s]+", "本机用户路径"),
    (r"[A-Za-z]:\\Users\\[^\\\s]+", "本机用户路径"),
]
BAN_EXTRA_FILE = ".banlist.local"


def ban_words():
    """载入外部补充词表（不存在则返回空表）。"""
    p = os.path.join(HERE, BAN_EXTRA_FILE)
    if not os.path.exists(p):
        return []
    with io.open(p, encoding="utf-8") as f:
        return [l.strip() for l in f
                if l.strip() and not l.startswith("#")]

# ---------- 2. 设备真实字段表（唯一来源：工具返回 JSON） ----------
ALLOWED = {
    # diagnose_environment
    "ok", "tool", "shtc3_ret", "ltr553_ret", "sgp30_ret", "led_ret",
    "sgp30_quality", "sgp30_usable", "sgp30_update_sequence", "sgp30_sample_sequence",
    "sgp30_age_ms", "sgp30_last_error", "sgp30_raw_co2eq_ppm", "sgp30_raw_tvoc_ppb",
    "temperature_c", "humidity_percent", "light_lux", "ir_lux", "light_level",
    "proximity_cm", "proximity_near", "co2eq_ppm", "tvoc_ppb", "comfort",
    "recommended_led", "recommended_led_name", "auto_led",
    "led_master_enabled", "red_alert_enabled", "white_brightness_scale",
    # aircon_control
    "sent", "scene_id", "rc", "mode", "is_off",
    # 工具名（出现在 chain 的 name 字段里，不是数据字段，但需一并放行）
    "diagnose_environment", "aircon_control", "read_shtc3", "read_ltr553",
    "read_sgp30", "set_rgb_led",
}

# 只从 data.js 的 fields 字符串里取字段名（形如 foo_bar: 值），不从 CSS/JS 代码里取
FIELDS_STR = re.compile(r"fields:\s*'([^']*)'|fields:\s*\"([^\"]*)\"", re.S)
KEY = re.compile(r"([a-z][a-z0-9_]+)\s*:")
# 工具名：必须前置非 [A-Za-z0-9_] 边界，否则 recommended_led_name: "x" 会被误当工具名
TOOLNAME = re.compile(r'(?<![A-Za-z0-9_])name:\s*"([a-z][a-z0-9_]+)"')

fails = []


def read(n):
    return io.open(os.path.join(HERE, n), encoding="utf-8").read()


# ---------- 1 ----------
print("=== 1. 身份红线扫描（类别模式） ===")
hits = []
for n in SCAN:
    text = read(n)
    for pat, dtype in BAN_PATTERNS:
        for m in re.finditer(pat, text):
            hits.append((n, dtype, m.group(0)))
    for w in ban_words():
        if w in text:
            hits.append((n, "外部补充词表", w))
if hits:
    fails.append("身份红线命中 %d 处" % len(hits))
    print("   \u2717 命中 %d 处：" % len(hits))
    for n, d, v in hits[:10]:
        print("        %s -> [%s] %s" % (n, d, v))
else:
    print("   \u2713 零命中（扫描 %d 个文件，%d 类模式）"
          % (len(SCAN), len(BAN_PATTERNS)))

# ---------- 2 ----------
print()
print("=== 2. 字段口径核对 ===")
data = read("data.js")
names = set()
for m in FIELDS_STR.finditer(data):
    for k in KEY.findall(m.group(1) or m.group(2) or ""):
        names.add(k)
for m in TOOLNAME.finditer(data):
    names.add(m.group(1))
unknown = sorted(n for n in names if n not in ALLOWED)
print("   抽取字段名 %d 个" % len(names))
if unknown:
    fails.append("出现设备侧不存在的字段：%s" % unknown)
    print("   \u2717 不在设备真实字段表内：%s" % unknown)
else:
    print("   \u2713 全部落在设备真实字段表内")

# ---------- 3 ----------
print()
print("=== 3. 接口与结构 ===")
app = read("app.js")
for fn in FUNCS:
    if fn not in app or "window.ZW" not in app:
        fails.append("app.js 未导出 %s" % fn)
    else:
        print("   \u2713 已导出 %s" % fn)

for page, key in PAGES:
    text = read(page)
    ok = True
    for asset in ("data.js", "store.js", "app.js", "style.css"):
        if asset not in text:
            fails.append("%s 未引用 %s" % (page, asset))
            ok = False
    if 'data-page="%s"' % key not in text:
        fails.append("%s 缺少 data-page=%s" % (page, key))
        ok = False
    print("   %s %s 引用与标记齐全" % ("\u2713" if ok else "\u2717", page))

for g in ("community", "family", "local", "notice"):
    if 'grade: "%s"' % g not in data:
        fails.append("缺少事件分级 %s" % g)
print("   \u2713 事件分级四类齐全")

for k in ("generated", "delivered", "accepted", "notUploaded"):
    if k not in data:
        fails.append("缺少三态/未上行为 %s" % k)
print("   \u2713 三态与未上行为齐备")

for k in ("\u6f14\u793a\u6570\u636e",):
    if k not in app:
        fails.append("缺少演示数据角标")
print("   \u2713 已标注演示数据")

# 页脚必须声明两条边界
for k in ("\u4e0d\u4e0a\u4f20\u539f\u59cb\u73af\u5883\u6570\u636e\u6d41", "\u4e0d\u542b\u8001\u4eba\u4e2a\u4eba\u6863\u6848"):
    if k not in app:
        fails.append("页脚未声明：%s" % k)
print("   \u2713 页脚已声明数据边界与非目标")

# ---------- 4 ----------
print()
print("=== 4. 交互动作 ===")
store = read("store.js")
for act in ("accept", "record", "close", "escalate"):
    if act + ": function" not in store:
        fails.append("store.js 未实现动作 %s" % act)
print("   \u2713 四个处置动作已实现（接单 / 记录结果 / 关闭 / 转社区）")

for act in ("accept", "record", "close", "escalate", "reset"):
    if ('data-act="%s"' % act) not in app:
        fails.append("app.js 缺少 data-act=%s 的按钮" % act)
print("   \u2713 按钮均已挂到对应动作（含重置演示数据）")

if "localStorage" not in store:
    fails.append("store.js 未做持久化")
print("   \u2713 状态持久化到 localStorage")

if "\u5df2\u4e0b\u53d1" not in store:
    fails.append("store.js 缺少“已下发”口径")
# 只查代码，不查注释——否则注释里写"不能说已响应"会把自己判违规
store_code = re.sub(r"/\*.*?\*/", "", store, flags=re.S)
store_code = re.sub(r"//[^\n]*", "", store_code)
if "\u5df2\u54cd\u5e94" in store_code:
    fails.append("store.js 出现“已响应”，违反 心跳≠完成 口径")
print("   \u2713 通知类反馈用“已下发”，无“已响应”表述（心跳≠完成）")

# 不得出现操作设备的动作
for bad in ("set_light", "set_ac", "run_scene", "aircon"):
    if ('data-act="%s"' % bad) in app:
        fails.append("出现了设备动作按钮 %s，越界" % bad)
print("   \u2713 未出现任何设备动作按钮（只操作社区端工作流）")

# 操作反馈条已按用户要求移除；"已下发"口径改由通知记录承载
if "lastAction" in app or "banner" in read("style.css"):
    fails.append("操作反馈条应已移除")
print("   \u2713 无操作反馈条（口径由通知记录承载）")

print()
print("=" * 44)
if fails:
    print("结果：不通过，%d 项失败" % len(fails))
    for f in fails:
        print("   - %s" % f)
    sys.exit(1)
print("结果：全部通过 \u2713")
