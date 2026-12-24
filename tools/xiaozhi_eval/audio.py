# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""Prepare WAV fixtures offline. Only PCM bytes are sent to the board."""
import argparse
import array
from pathlib import Path
import sys
import wave

import yaml

RATE = 16_000
MAX_SECONDS = 15
SILENCE = 256
CASES = Path(__file__).with_name("cases.yaml")


def prompts(dataset):
    for case in dataset["cases"]:
        for index, text in enumerate(case["speak"], 1):
            yield f"{case['id']}-{index}", case, text


def read_pcm(path):
    with wave.open(str(path), "rb") as stream:
        count = stream.getnframes()
        if (stream.getnchannels(), stream.getsampwidth(), stream.getframerate()) != (1, 2, RATE):
            raise ValueError(f"{path}: expected mono 16 kHz S16LE WAV")
        if not 0 < count <= MAX_SECONDS * RATE:
            raise ValueError(f"{path}: expected 0 < duration <= {MAX_SECONDS}s")
        data = stream.readframes(count)
    if len(data) != count * 2:
        raise ValueError(f"{path}: truncated WAV")
    samples = array.array("h", data)
    if sys.byteorder != "little":
        samples.byteswap()
    # Keep the onset. T1 is the last sample over the threshold, before codec frame padding.
    for index in range(count - 1, -1, -1):
        if abs(samples[index]) >= SILENCE:
            return data[:2 * (index + 1)]
    raise ValueError(f"{path}: silent WAV")


def write_pcm(path, pcm):
    with wave.open(str(path), "wb") as stream:
        stream.setparams((1, 2, RATE, 0, "NONE", ""))
        stream.writeframes(pcm)


def synthesize(model, out, speed, dataset):
    import numpy as np
    import sherpa_onnx as sherpa

    vits = sherpa.OfflineTtsVitsModelConfig(
        model=str(model / "model.onnx"), tokens=str(model / "tokens.txt"),
        lexicon=str(model / "lexicon.txt"))
    config = sherpa.OfflineTtsConfig(
        model=sherpa.OfflineTtsModelConfig(vits=vits, num_threads=2),
        rule_fsts=",".join(str(model / f"{name}.fst") for name in ("number", "date", "phone")))
    if not config.validate():
        raise ValueError("Invalid MeloTTS model directory")
    speaker = sherpa.OfflineTts(config)
    out.mkdir(exist_ok=True, parents=True)
    for key, _, text in prompts(dataset):
        path = out / f"{key}.wav"
        audio = speaker.generate(text, speed=speed)
        samples = np.asarray(audio.samples)
        if samples.size == 0:
            raise ValueError(f"{key}: no audio generated")
        pcm = np.interp(np.arange(0, len(samples), audio.sample_rate / RATE), np.arange(len(samples)), samples)
        write_pcm(path, (pcm.clip(-1, 1) * 32767).astype("<i2").tobytes())
        print(f"{key} {len(read_pcm(path)) / (RATE * 2):.2f}s", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--model", type=Path, required=True, help="Unpacked vits-melo-tts-zh_en")
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--speed", type=float, default=1.0)
    parser.add_argument("--cases", type=Path, default=CASES)
    args = parser.parse_args()
    synthesize(args.model, args.out, args.speed, yaml.safe_load(args.cases.read_text(encoding="utf-8")))
