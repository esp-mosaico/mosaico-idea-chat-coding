# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""Prefix the zlib-compressed ESP-SR model pack with its little-endian size."""

import struct
import sys
import zlib
from pathlib import Path

if __name__ == "__main__":
    models = Path(sys.argv[1]).read_bytes()
    Path(sys.argv[2]).write_bytes(struct.pack("<I", len(models)) + zlib.compress(models, 9))
