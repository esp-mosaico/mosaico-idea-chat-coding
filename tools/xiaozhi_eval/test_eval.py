# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""Offline checks for the corpus, trace attribution, strict scoring and aggregation."""
import argparse
import io
import json
from contextlib import redirect_stdout
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import Mock, patch
import wave

import yaml

from audio import CASES, RATE, prompts, read_pcm, write_pcm
from run import Board, run
from score import agent_errors, app_errors, report, score, summarize

DATA = yaml.safe_load(CASES.read_text(encoding="utf-8"))
SCENARIOS = {case["id"]: case for case in DATA["cases"]}


def call(name, action, delay=1000, **kwargs):
    return {"name": name, "arguments": {"action": action, **kwargs}, "at_us": 2000000 + delay * 1000}


def example(code, *calls, **extra):
    trace = {"error": "ESP_OK", "start_us": 1000000, "end_us": 2000000, "stt_us": 2300000,
             "consumed_bytes": 32000, "sent_frames": 22, "stt": "测试", "reply_us": 4000000,
             "calls": calls, **extra}
    return {"key": code + "-1", "trace": trace, "pcm_bytes": 32000, "duration_ms": 1000,
            "voice": "test", "repeat": 1, "prompt": SCENARIOS[code]["speak"][0]}


def evaluate(code, *calls, **extra):
    return score(example(code, *calls, **extra), SCENARIOS[code], DATA)


class RoutingTest(unittest.TestCase):
    def test_all_prompts_and_mock_catalog(self):
        root = Path(__file__).resolve().parents[2]
        fixture = root / "components/lua_modules/lua_module_xiaozhi/src/xiaozhi_eval_apps.json"
        apps = json.loads(fixture.read_text(encoding="utf-8"))
        self.assertEqual(set(apps["describe"]), {a["app_id"] for a in apps["list"]["apps"]})
        keys = set()
        for key, case, text in prompts(DATA):
            self.assertNotIn(key, keys)
            keys.add(key)
            expect = case["expect"]
            if expect["name"] == "agent":
                self.assertEqual(agent_errors({"text": text}, expect, DATA["checks"]), [], key)
            if expect["name"] == "apps":
                fields = expect["fields"]
                app = apps["describe"][fields["app_id"]]
                if "command" in fields:
                    params = app["commands"][fields["command"]]["parameters"]
                    self.assertTrue(fields["payload"].keys() <= params.keys())
                self.assertEqual(app_errors(fields, expect), [])

    def test_first_action_excludes_discovery_and_later_repair(self):
        row = evaluate("A03", call("apps", "list", 550), call("agent", "ask", 1200),
                       call("apps", "start", 1500, app_id="pixel_studio"))
        self.assertFalse(row["route"])
        self.assertEqual((row["stt_ms"], row["first_tool_ms"], row["action_ms"]), (300, 550, 1200))
        self.assertIsNone(row["params"])
        wrong_action = evaluate("A07", call("apps", "start", app_id="pixel_studio"))
        self.assertTrue(wrong_action["route"])
        self.assertFalse(wrong_action["hit"])

    def test_strict_payload_and_supported_equivalents(self):
        def invoke(case, **payload):
            return evaluate(case, call("apps", "invoke", app_id="pixel_studio",
                                       command="control", payload=payload))
        self.assertTrue(invoke("A04", mode="lamp", color="#0000ff", brightness=20)["complete"])
        self.assertTrue(invoke("A07", x=3, y=2, color="ff0000")["complete"])
        self.assertFalse(invoke("A07", x=2, y=3, color="ff0000")["params"])
        self.assertFalse(invoke("A05", brightness="40")["params"])
        self.assertFalse(invoke("A05", brightness=40, mode="lamp")["params"])

    def test_critical_agent_constraints(self):
        text = "每周六15:00自动打开Flappy Bird，现在不打开"
        self.assertTrue(evaluate("G02", call("agent", "ask", text=text))["complete"])
        for wrong in [text.replace("15:00", "14:00"), text.replace("不打开", "打开"), ""]:
            self.assertFalse(evaluate("G02", call("agent", "ask", text=wrong))["params"])
        self.assertFalse(evaluate("G02", call("agent", "ask", text=text, claw_session_id=True))["params"])

    def test_no_action_requires_reply_and_valid_audio(self):
        self.assertTrue(evaluate("N01")["complete"])
        self.assertEqual(evaluate("N01", reply_us=0)["actual"], "timeout")
        self.assertEqual(evaluate("N01", stt="")["actual"], "timeout")
        self.assertEqual(evaluate("N01", end_us=0)["actual"], "incomplete")
        self.assertEqual(evaluate("N01", cancelled=True)["actual"], "error")
        self.assertTrue(evaluate("N04", call("apps", "list"))["forbidden_discovery"])
        self.assertFalse(evaluate("N04", call("apps", "list"))["complete"])

    def test_conditional_denominators_and_time_budgets(self):
        rows = [evaluate("A03", call("apps", "start", 2100, app_id="pixel_studio")),
                evaluate("A01", call("apps", "start", 800, app_id="flappybird")),
                evaluate("G03", reply_us=0), evaluate("A02", error="ESP_FAIL"),
                evaluate("N01", call("agent", "ask")), evaluate("N02")]
        stats = summarize(rows)
        self.assertEqual(stats["valid"], 5)
        self.assertEqual(stats["false_trigger"]["pct"], 50)
        self.assertEqual(stats["all"]["hit"]["n"], 3)
        self.assertEqual(stats["all"]["params"], {"n": 2, "hits": 1, "pct": 50})
        self.assertEqual(stats["all"]["within"]["2"]["hits"], 0)
        self.assertEqual(stats["all"]["within"]["5"]["hits"], 1)
        self.assertEqual(stats["all"]["complete_ms"]["p50"], 2100)
        self.assertEqual(stats["paired"], {"n": 1, "hits": 0, "pct": 0})

    def test_replay_and_html_escaping(self):
        with TemporaryDirectory() as temp:
            directory = Path(temp)
            with redirect_stdout(io.StringIO()):
                report([example("N01", stt="<script>alert(1)</script>")], DATA, directory)
            content = (directory / "report.html").read_text(encoding="utf-8")
            self.assertNotIn("<script>alert", content)
            self.assertIn("&lt;script&gt;", content)
            self.assertTrue((directory / "results.csv").exists())


class InputTest(unittest.TestCase):
    @patch("run.Board")
    def test_repeats_send_only_pcm_and_playback_checks_the_hash(self, mock_board):
        mock_board.return_value.info = {"boot_id": "test"}
        mock_board.return_value.inject.return_value = example("N01")["trace"]
        with TemporaryDirectory() as temp, redirect_stdout(io.StringIO()):
            voice = Path(temp) / "voice"
            voice.mkdir()
            pcm = b"\x00\x01" * RATE
            write_pcm(voice / "N01-1.wav", pcm + bytes(12))
            out = Path(temp) / "out"
            args = argparse.Namespace(out=out, wav=[voice], cases=CASES, seed=42, repeat=2,
                                      board="http://example.invalid", only="N01-1", save_audio=True)
            run(args)
            sent = mock_board.return_value.inject.call_args_list
            self.assertEqual([req.args for req in sent], [(pcm,), (pcm,)])
            self.assertEqual((out / "report.html").read_text(encoding="utf-8").count("<audio "), 2)
            rows = [json.loads(line) for line in (out / "traces.jsonl").read_text(encoding="utf-8").splitlines()]
            write_pcm(out / "audio/voice/N01-1.wav", b"\xff\x7f")
            report(rows, DATA, out)
            self.assertNotIn("<audio ", (out / "report.html").read_text(encoding="utf-8"))
            with self.assertRaises(FileExistsError):
                run(args)

    def test_trim_and_reject_unsupported_audio(self):
        with TemporaryDirectory() as temp:
            path = Path(temp) / "sample.wav"
            for rate, data in [(RATE, b"\x00\x00\x00\x01\x00\x00"), (RATE, bytes(4)), (8000, bytes(4))]:
                with wave.open(str(path), "wb") as stream:
                    stream.setparams((1, 2, rate, 0, "NONE", ""))
                    stream.writeframes(data)
                if any(data):
                    self.assertEqual(read_pcm(path), data[:-2])
                else:
                    with self.assertRaises(ValueError):
                        read_pcm(path)

    @patch("run.time.sleep", return_value=None)
    def test_do_not_score_a_reboot_or_other_generation(self, _sleep):
        board = Board.__new__(Board)
        board.info = {"boot_id": "first"}
        accepted = {"boot_id": "first", "generation": 4}
        for response in [dict(accepted, generation=5), dict(accepted, boot_id="other")]:
            board.request = Mock(side_effect=[accepted, response])
            with self.assertRaises(RuntimeError):
                board.inject(bytes(2))
            self.assertEqual(board.request.call_count, 2)


if __name__ == "__main__":
    unittest.main()
