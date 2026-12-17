# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""Run one isolated voice conversation for each WAV, then score the JSONL trace."""
import argparse
from datetime import datetime, timezone
import hashlib
import http.client
import json
from pathlib import Path
import random
import time
import urllib.error
import urllib.request

import yaml

from audio import CASES, RATE, prompts, read_pcm, write_pcm
from score import report, score

ENDPOINT = "/api/xiaozhi/eval"
POLL_INTERVAL = 0.35
HOST_TIMEOUT = 65
REQUEST_TIMEOUT = 12


class Board:
    def __init__(self, base):
        self.base = base.rstrip("/")
        self.client = urllib.request.build_opener(urllib.request.ProxyHandler({}))
        status = self.request("/api/status")
        if not status.get("runtime_ready") or not status.get("wifi_connected"):
            raise RuntimeError("Board runtime or Wi-Fi is not ready")
        self.info = {key: status[key] for key in ("boot_id", "firmware_version", "board")}
        try:
            snapshot = self.request()
        except urllib.error.HTTPError as error:
            if error.code == 404:
                raise RuntimeError("The board needs CONFIG_APP_XIAOZHI_EVAL=y") from error
            raise
        if snapshot["running"] or snapshot["state"] == "disabled":
            raise RuntimeError(f"Xiaozhi unavailable: {snapshot['state']}")

    def request(self, path=ENDPOINT, pcm=None):
        headers = {"Content-Type": "application/octet-stream"} if pcm is not None else {}
        req = urllib.request.Request(self.base + path, data=pcm, headers=headers)
        with self.client.open(req, timeout=REQUEST_TIMEOUT) as response:
            return json.load(response)

    def inject(self, pcm):
        # Never retry a POST. It may already have started a new conversation.
        accepted = self.request(pcm=pcm)
        generation = accepted["generation"]
        deadline = time.monotonic() + HOST_TIMEOUT
        while time.monotonic() < deadline:
            time.sleep(POLL_INTERVAL)
            try:
                trace = self.request()
            except urllib.error.HTTPError:
                raise
            except (OSError, http.client.HTTPException):
                continue
            if (accepted["boot_id"] != self.info["boot_id"] or trace["boot_id"] != accepted["boot_id"]
                    or trace["generation"] != generation):
                raise RuntimeError("Board rebooted or conversation was replaced")
            if not trace["running"]:
                return trace
            if trace["state"] == "pairing":
                raise RuntimeError("Xiaozhi needs pairing")
        raise TimeoutError(f"Conversation {generation} did not finish. Check board before retrying.")


def jobs(args, dataset):
    selected = {part.strip() for part in args.only.split(",")} if args.only else set()
    items = list(prompts(dataset))
    if not items or len(items) != len({key for key, _, _ in items}):
        raise ValueError("Expected a nonempty corpus with unique phrase IDs")
    missing = selected - {key for key, _, _ in items} - {case["id"] for _, case, _ in items}
    if missing:
        raise ValueError(f"Unknown scenarios: {sorted(missing)}")
    if args.repeat < 1 or len({d.name for d in args.wav}) != len(args.wav):
        raise ValueError("Use a positive repeat count and unique voice directory names")
    batch = []
    for voice in args.wav:
        for key, case, text in items:
            if selected and key not in selected and case["id"] not in selected:
                continue
            path = voice / f"{key}.wav"
            read_pcm(path)  # Fail before the first POST if any fixture is missing or invalid.
            batch.append((path, case, text))
    rng = random.Random(args.seed)
    for iteration in range(1, args.repeat + 1):
        order = batch.copy()
        if args.seed is not None:
            rng.shuffle(order)
        for path, case, text in order:
            yield iteration, path, case, text


def run(args):
    if args.out.exists() and any(args.out.iterdir()):
        raise FileExistsError(f"Choose an empty result directory: {args.out}")
    config = args.cases.read_bytes()
    dataset = yaml.safe_load(config)
    batch = list(jobs(args, dataset))
    board = Board(args.board)
    print(board.info, flush=True)
    args.out.mkdir(parents=True, exist_ok=True)
    records = []
    with (args.out / "traces.jsonl").open("x", encoding="utf-8") as output:
        (args.out / "cases.yaml").write_bytes(config)
        try:
            for iteration, path, case, text in batch:
                pcm = read_pcm(path)
                if args.save_audio:
                    recording = args.out / "audio" / path.parent.name / path.name
                    recording.parent.mkdir(parents=True, exist_ok=True)
                    if not recording.exists():
                        write_pcm(recording, pcm)
                row = {
                    **board.info, "key": path.stem, "voice": path.parent.name, "repeat": iteration,
                    "seed": args.seed, "planned": len(batch),
                    "prompt": text, "pcm_bytes": len(pcm), "pcm_sha256": hashlib.sha256(pcm).hexdigest(),
                    "timestamp": datetime.now(timezone.utc).isoformat(), "duration_ms": len(pcm) * 500 / RATE,
                }
                try:
                    row["trace"] = board.inject(pcm)
                except (OSError, ValueError, KeyError, RuntimeError, http.client.HTTPException) as error:
                    row["host_error"] = str(error)
                    raise
                finally:
                    output.write(json.dumps(row, ensure_ascii=False) + "\n")
                    output.flush()
                    records.append(row)
                result = score(row, case, dataset)
                print(f"[{len(records)}/{len(batch)}] {path.stem} {result['actual']} "
                      f"params={result['params']} latency={result['action_ms']} ms "
                      f"{row['trace'].get('stt', '')}", flush=True)
                if result["actual"] == "error" and not row["trace"].get("start_us"):
                    raise RuntimeError(f"Audio never started: {row['trace']['error']}")
        finally:
            report(records, dataset, args.out)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--board", required=True, help="Base URL, e.g. http://192.168.1.42")
    parser.add_argument("--wav", type=Path, action="append", required=True, help="One directory per voice")
    parser.add_argument("--cases", type=Path, default=CASES)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--save-audio", action="store_true", help="Keep injected WAVs for report playback")
    parser.add_argument("--only", help="Comma-separated scenarios or phrases, e.g. A03,G03-1,N01")
    parser.add_argument("--repeat", type=int, default=1)
    parser.add_argument("--seed", type=int, help="Shuffle each repetition with this seed")
    run(parser.parse_args())
