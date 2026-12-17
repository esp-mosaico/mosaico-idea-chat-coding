# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""Self-contained Chinese report, including individual decisions and input evidence."""
import hashlib
from html import escape
import json
from pathlib import Path
from urllib.parse import quote
import wave

from audio import read_pcm


def pct(value):
    if not value["n"]:
        return "—"
    return f'{value["pct"]:g}% <small>{value["hits"]}/{value["n"]}</small>'


def seconds(value):
    return "—" if value is None else f"{value / 1000:.2f} s"


def table(headers, lines):
    heading = "".join(f"<th>{v}</th>" for v in headers)
    body = "".join("<tr>" + "".join(f"<td>{item}</td>" for item in row) + "</tr>" for row in lines)
    return f'<div class="scroll"><table><thead><tr>{heading}</tr></thead><tbody>{body}</tbody></table></div>'


def diagnostic(row):
    if row["actual"] in ("incomplete", "error"):
        return "采集异常"
    if row["actual"] == "timeout":
        return "超时"
    if row["complete"]:
        return "符合预期"
    if row["target"] == "none":
        return "误触发" if row["business_call"] else "违规查询"
    if row["actual"] == "none":
        return "未调用"
    if not row["route"]:
        return "路由错误"
    return "动作错误" if not row["hit"] else "参数不符"


def player(record, out):
    voice, key = record["voice"], record["key"]
    if any(Path(value).name != value or value in ("", ".", "..") for value in (voice, key)):
        return ""
    wav = out / "audio" / voice / (key + ".wav")
    if not wav.is_file():
        return ""
    try:
        if hashlib.sha256(read_pcm(wav)).hexdigest() == record.get("pcm_sha256"):
            url = quote(wav.relative_to(out).as_posix())
            return f'<audio controls preload="none" src="{url}"></audio>'
    except (OSError, ValueError, wave.Error, EOFError):
        pass
    return "<p>音频与采集记录不匹配，已停用回放。</p>"


def detail(row, record, case, out):
    trace = record.get("trace", {})
    actual = row["actual"]
    if row["action"]:
        actual += "." + str(row["action"])
    status = diagnostic(row)
    category = "pass" if row["complete"] else "fail"
    payload = {"预期": case["expect"], "调用顺序": trace.get("calls", []),
               "语音结束至转写 (ms)": row["stt_ms"], "语音结束至首次工具请求 (ms)": row["first_tool_ms"],
               "音频时长 (ms)": row["duration_ms"], "注入计时与音频时长差 (ms)": row["pacing_error_ms"],
               "会话编号": row["generation"], "PCM SHA-256": record.get("pcm_sha256")}
    if row["error"]:
        payload["错误"] = row["error"]
    if row["stt_unmatched"]:
        payload["转写中未匹配的要求"] = row["stt_unmatched"]
    if row["missing_or_wrong"]:
        payload["请求中缺失或不符的参数"] = row["missing_or_wrong"]
    return f"""
    <details class="{category}" data-target="{escape(row['target'])}">
    <summary><b>{escape(row['key'])}</b><span>{escape(row['prompt'])}</span>
    <code>{escape(actual)}</code><span>{seconds(row['action_ms'])}</span><strong>{status}</strong></summary>
    <div class="detail"><p>{escape(row['voice'])} · 第 {row['repeat']} 轮 · 转写　{escape(row['stt'] or '未收到')}</p>
    {player(record, out)}
    <pre>{escape(json.dumps(payload, ensure_ascii=False, indent=2))}</pre></div></details>"""


def render(stats, rows, records, cases, out):
    overall = stats["all"]
    info = records[0]
    names = {"apps.start": "打开 App", "apps.invoke": "操作 App", "agent.ask": "委派 Agent"}
    groups = [(names[key], data) for key, data in stats["groups"].items()]
    groups += [("App 合计", stats["apps"]), ("全部应调用", overall)]
    rates = table(["预期", "路由正确", "调用命中", "参数准确", "完整命中", "2 秒内完整", "5 秒内完整", "10 秒内完整"],
                  [[name, *(pct(group[key]) for key in ("route", "hit", "params", "complete")),
                    *(pct(group["within"][str(t)]) for t in (2, 5, 10))] for name, group in groups])
    matrix = table(["预期 ＼ 实际", "App", "Agent", "其他", "未调用", "超时", "注入不完整", "错误"],
                   [[label, *stats["matrix"][key].values()] for key, label in
                    (("apps", "App"), ("agent", "Agent"), ("none", "不操作"))])
    times = [("转写", stats["stt_ms"]), ("首次工具请求（含查询）", stats["first_tool_ms"]),
             ("首次业务请求", overall["action_ms"]), ("完整命中", overall["complete_ms"])]
    times += [(name + " · 完整命中", group["complete_ms"]) for name, group in groups[:3]]
    latency = table(["从语音结束计时", "样本数", "P50", "P90", "P95"],
                    [[name, group["n"], *(seconds(group[key]) for key in ("p50", "p90", "p95"))]
                     for name, group in times])
    details = "".join(detail(r, rec, cases[r["key"].split("-")[0]], out) for r, rec in zip(rows, records))
    cards = "".join(f"<div>{name}<b>{pct(data)}</b></div>" for name, data in
                    (("调用命中率", overall["hit"]), ("命中后的参数准确率", overall["params"]),
                     ("完整命中率", overall["complete"]), ("对照组误触发率", stats["false_trigger"])))
    return f"""<!doctype html><html lang="zh-CN"><meta charset="utf-8">
    <meta name="viewport" content="width=device-width, initial-scale=1">
    <title>小智语音调用评测</title><style>{STYLE}</style>
    <main><header>ESP-CLAW　 /　 {escape(info.get("board", ""))}　 /　 {escape(info.get("firmware_version", ""))}
    </header><h1>小智语音调用评测</h1>
    <p>板端 PCM 注入 · App 与 Agent 均为 Mock · 计划 {info.get('planned', stats['total'])} 条 ·
    {stats['valid']} / {stats['total']} 条有效 ·
    {stats["timeouts"]} 条超时 · {escape(info.get("timestamp", "")[:10])} UTC</p>
    <section>{cards}</section>
    <h2>小智把请求交给了谁</h2>{matrix}
    <p>对照组符合预期 {pct(stats['controls_ok'])}。明确禁止调用工具时，仍有 {stats['forbidden_discovery']} 条发起目录或状态查询。</p>
    <h2>调用和参数</h2>{rates}
    <p>路由只看工具名，调用命中还要求动作正确。参数准确率只统计调用命中的样本。
    完整命中要求路由、动作和参数全对，漏调和超时留在分母里。配对口令两边均完整命中 {pct(stats['paired'])}。</p>
    <p>Agent 参数按关键要求逐项匹配。转写中可匹配全部要求时，Agent 调用命中率为 {pct(stats["agent_stt_matched"]["hit"])}。
    规则匹配可能漏掉同义表述或误判否定句，可展开样本复核。</p>
    <h2>用户说完后等了多久</h2>{latency}
    <p>按板端时钟统计。首次业务请求包含错误调用，排除目录和状态查询。业务耗时只统计应调用且有时间证据的样本，不含执行和播报。</p>
    <h2>逐条核对</h2><nav><select id="target" aria-label="预期路由"><option value="">全部预期</option>
    <option value="apps">App</option><option value="agent">Agent</option><option value="none">不操作</option></select>
    <label><input type="checkbox" id="fail"> 只看未通过</label><span id="count"></span></nav>
    {details}</main><script>{SCRIPT}</script></html>"""


STYLE = """
*{box-sizing:border-box}body{margin:0;background:#f4f6f8;color:#182d40;font:15px/1.65 system-ui,sans-serif}
main{margin:auto;padding:36px 4% 80px;max-width:1250px}header,small,p{color:#516477}
header{font-size:13px;letter-spacing:1px}h1{font-size:32px;margin:8px 0}h2{margin:34px 0 12px;font-size:20px}
p{margin:8px 0}section{display:grid;grid-template-columns:repeat(auto-fit,minmax(195px,1fr));gap:12px;margin-top:20px}
section div,details,.scroll{background:white;border:1px solid #dbe3e8;border-radius:10px}
section div{padding:16px 20px}section b{display:block;font-size:27px;color:#006f66}
small{font-size:12px;font-weight:400;display:inline-block}.scroll{overflow-x:auto}
table{border-collapse:collapse;width:100%;font-variant-numeric:tabular-nums;text-align:right;white-space:nowrap}
td,th{padding:10px 14px;border-bottom:1px solid #edf0f4}th{background:#e9eff3}td:first-child,th:first-child{text-align:left}
nav{margin:12px 0;display:flex;gap:20px;align-items:center}select{padding:6px}details{margin:7px 0}
summary{display:grid;cursor:pointer;align-items:center;padding:14px;gap:12px;grid-template-columns:70px 1fr 125px 80px 78px}
summary b:before{content:"＋ ";color:#587081}details[open] summary b:before{content:"－ "}
strong{color:#046d5b}.fail strong{color:#af4816}code,pre{white-space:pre-wrap;overflow-wrap:anywhere}
.detail{padding:0 18px 10px}pre{padding:14px;background:#f4f6f8;font-size:13px}
@media(max-width:720px){summary{grid-template-columns:1fr 1fr 1fr}summary span:first-of-type{grid-column:span 2}}
"""
SCRIPT = """
const target = document.querySelector('#target'), fail = document.querySelector('#fail');
function filter() {
  let count = 0;
  for (const item of document.querySelectorAll('details')) {
    item.hidden = !!((target.value && item.dataset.target !== target.value) ||
                  (fail.checked && item.classList.contains('pass')));
    if (!item.hidden) count++;
  }
  document.querySelector('#count').textContent = count + ' 条';
}
target.onchange = fail.onchange = filter;
filter();
"""
