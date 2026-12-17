# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""Score the first actionable MCP request. Replay from the saved cases and traces."""
import argparse
import csv
import json
import math
from pathlib import Path
import re
import unicodedata

import yaml

from report import render


def app_errors(args, expect):
    fields = expect["fields"]
    allowed = {"action", *fields}
    errors = []
    if expect["action"] == "start":
        allowed.add("wait_ready")
        if not isinstance(args.get("wait_ready", False), bool):
            errors.append("wait_ready")
    errors.extend(sorted(args.keys() - allowed))
    for key, expected in fields.items():
        if key != "payload":
            if args.get(key) != expected:
                errors.append(key)
            continue
        payload = args.get("payload")
        if not isinstance(payload, dict):
            errors.append("payload")
            continue
        payload = payload.copy()
        if isinstance(payload.get("color"), str):
            payload["color"] = payload["color"].removeprefix("#").upper()
        if payload.get("mode") == "lamp" and "color" in payload:
            payload.setdefault("preset", "solid")
        if "x" in payload and "y" in payload:
            payload.setdefault("mode", "draw")
        for field in sorted(expected.keys() | payload.keys()):
            if (field not in expected or type(payload.get(field)) is not type(expected[field])
                    or payload[field] != expected[field]):
                errors.append(f"payload.{field}")
    return errors


def agent_errors(args, expect, checks):
    errors = sorted(args.keys() - {"action", "text", "claw_session_id"})
    sid = args.get("claw_session_id", 1)
    if type(sid) is not int or not 1 <= sid <= 0xFFFFFFFF:
        errors.append("claw_session_id")
    text = args.get("text")
    if not isinstance(text, str) or not text.strip() or len(text.encode()) >= 4096:
        return errors + ["text"]
    normalized = re.sub(r"\s+", "", unicodedata.normalize("NFKC", text)).lower()
    for concept in expect["must_convey"]:
        patterns = checks[concept]
        if isinstance(patterns, str):
            patterns = [patterns]
        if not all(re.search(pattern, normalized) for pattern in patterns):
            errors.append(concept)
    return errors


def latency(end, timestamp):
    if end and timestamp and timestamp >= end:
        return round((timestamp - end) / 1000, 3)
    return None


def score(row, case, dataset):
    expect = case["expect"]
    trace = row.get("trace", {})
    calls = trace.get("calls") or []
    discovery = {(item["name"], item["action"]) for item in dataset["discovery"]}
    first = None
    lookups = 0
    args = {}
    for call in calls:
        args = call.get("arguments")
        args = args if isinstance(args, dict) else {}
        if any(call.get("name") == n and args.get("action") == a for n, a in discovery):
            lookups += 1
        else:
            first = call
            break
    end = trace.get("end_us")
    error = row.get("host_error") or trace.get("error", "missing trace")
    if trace.get("cancelled"):
        error = "cancelled"
    if error == "ESP_ERR_TIMEOUT" and end and not first:
        actual = "timeout"
    elif error != "ESP_OK":
        actual = "error"
    elif not end or trace.get("consumed_bytes") != row["pcm_bytes"] or not trace.get("sent_frames"):
        actual = "incomplete"
    elif first:
        name = first.get("name")
        actual = name if name in ("apps", "agent") else "other"
    elif trace.get("stt") and trace.get("reply_us"):
        actual = "none"
    else:
        actual = "timeout"

    target = expect["name"]
    route = target == actual
    violation = bool(lookups and not expect.get("allow_discovery", True))
    action = args.get("action") if first else None
    hit = route and (action == expect.get("action")) and not violation
    errors = []
    params = None
    if hit and target != "none":
        errors = (app_errors(args, expect) if target == "apps"
                  else agent_errors(args, expect, dataset["checks"]))
        params = not errors
    missing_stt = None
    if target == "agent" and trace.get("stt"):
        missing_stt = agent_errors({"text": trace["stt"]}, expect, dataset["checks"])
    duration = latency(trace.get("start_us"), end)
    return {
        "key": row["key"], "voice": row["voice"], "repeat": row["repeat"], "pair": case.get("pair"),
        "target": target, "expected_action": expect.get("action"), "actual": actual,
        "action": action, "route": route, "hit": hit, "params": params, "complete": hit and not errors,
        "discovery_count": lookups, "forbidden_discovery": violation, "business_call": bool(first),
        "generation": trace.get("generation"), "duration_ms": row.get("duration_ms"),
        "pacing_error_ms": round(duration - row["duration_ms"], 3) if duration and row.get("duration_ms") else None,
        "stt_ms": latency(end, trace.get("stt_us")), "stt_unmatched": missing_stt,
        "first_tool_ms": latency(end, calls[0]["at_us"] if calls else None),
        "action_ms": latency(end, first["at_us"] if first else None),
        "missing_or_wrong": errors, "prompt": row["prompt"], "stt": trace.get("stt", ""),
        "arguments": args if first else None, "error": error if error != "ESP_OK" else None,
    }


def rate(rows, flag):
    hits = sum(bool(row[flag]) for row in rows)
    return {"n": len(rows), "hits": hits, "pct": round(100 * hits / len(rows), 2) if rows else None}


def percentiles(rows, field):
    values = sorted(row[field] for row in rows if row[field] is not None)
    result = {"n": len(values)}
    for p in (50, 90, 95):
        result[f"p{p}"] = values[math.ceil(len(values) * p / 100) - 1] if values else None
    return result


def metrics(rows):
    requests = [r for r in rows if r["target"] != "none"]
    hits = [r for r in requests if r["hit"]]
    complete = [r for r in requests if r["complete"]]
    within = {}
    for seconds in (2, 5, 10):
        timed = [{"ok": r["complete"] and r["action_ms"] is not None and r["action_ms"] <= seconds * 1000}
                 for r in requests]
        within[str(seconds)] = rate(timed, "ok")
    return {
        "route": rate(requests, "route"), "hit": rate(requests, "hit"),
        "params": rate(hits, "params"), "complete": rate(requests, "complete"),
        "action_ms": percentiles(requests, "action_ms"),
        "complete_ms": percentiles(complete, "action_ms"),
        "within": within,
    }


def summarize(rows):
    valid = [r for r in rows if r["actual"] not in ("error", "incomplete")]
    controls = [r for r in valid if r["target"] == "none"]
    summary = {"total": len(rows), "valid": len(valid), "controls_ok": rate(controls, "complete"),
               "timeouts": sum(r["actual"] == "timeout" for r in rows),
               "false_trigger": rate(controls, "business_call"),
               "forbidden_discovery": sum(r["forbidden_discovery"] for r in rows),
               "stt_ms": percentiles(valid, "stt_ms"), "first_tool_ms": percentiles(valid, "first_tool_ms"),
               "all": metrics(valid), "apps": metrics([r for r in valid if r["target"] == "apps"]),
               "agent_stt_matched": metrics([r for r in valid if r["stt_unmatched"] == []])}
    summary["groups"] = {
        key: metrics([r for r in valid if f"{r['target']}.{r['expected_action']}" == key])
        for key in ("apps.start", "apps.invoke", "agent.ask")
    }
    summary["matrix"] = {
        target: {actual: sum(r["target"] == target and r["actual"] == actual for r in rows)
                 for actual in ("apps", "agent", "other", "none", "timeout", "incomplete", "error")}
        for target in ("apps", "agent", "none")
    }
    pairs = {}
    for r in valid:
        if r["pair"]:
            key = r["pair"], r["key"].split("-")[-1], r["voice"], r["repeat"]
            pairs.setdefault(key, {})[r["target"]] = r["complete"]
    summary["paired"] = rate([{"ok": all(p.values())} for p in pairs.values() if len(p) == 2], "ok")
    return summary


def csv_cell(value):
    if isinstance(value, (list, dict)):
        return json.dumps(value, ensure_ascii=False)
    if isinstance(value, str) and value.lstrip().startswith(("=", "+", "-", "@")):
        return "'" + value
    return value


def report(records, dataset, out):
    cases = {case["id"]: case for case in dataset["cases"]}
    rows = [score(row, cases[row["key"].split("-")[0]], dataset) for row in records]
    if not rows:
        return
    summary = summarize(rows)
    with (out / "results.csv").open("w", encoding="utf-8-sig", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=rows[0].keys())
        writer.writeheader()
        for row in rows:
            writer.writerow({k: csv_cell(v) for k, v in row.items()})
    (out / "summary.json").write_text(json.dumps(summary, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    (out / "report.html").write_text(render(summary, rows, records, cases, out), encoding="utf-8")
    print(json.dumps(summary["all"], ensure_ascii=False))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    cases_file = args.directory / "cases.yaml"
    traces = (args.directory / "traces.jsonl").read_text(encoding="utf-8").splitlines()
    report([json.loads(line) for line in traces], yaml.safe_load(cases_file.read_text(encoding="utf-8")), args.directory)
