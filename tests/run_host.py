"""Build production sources against deterministic hardware doubles under sanitizers."""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory() as d:
    # The test translation unit supplies all peripheral interfaces before including firmware.
    for name in ("Arduino Adafruit_GFX Adafruit_SSD1306 NimBLEDevice Preferences "
                 "RadioLib SPI Wire mbedtls/aes mbedtls/sha256").split():
        header = Path(d, name + ".h")
        header.parent.mkdir(exist_ok=True)
        header.touch()
    for hopping, ble, fragments in [(1, 1, 1), (0, 1, 1), (0, 0, 0)]:
        print(f"FHSS={hopping} BLE={ble} fragmentation={fragments}", flush=True)
        exe = Path(d, "test")
        subprocess.run([os.getenv("CXX", "clang++"), "-std=c++17", "-g", "-O1",
                        "-fno-omit-frame-pointer", "-fsanitize=address,undefined",
                        "-fno-sanitize-recover=all", "-I", d, "-I", "src",
                        "-DBOARD_HELTEC_V3=1", f"-DENABLE_FREQ_HOPPING={hopping}",
                        f"-DENABLE_BLE_MESH={ble}", f"-DENABLE_MESSAGE_FRAGMENTATION={fragments}",
                        "tests/regression.cpp", "src/compression.cpp", "-o", exe],
                       cwd=root, check=True)
        subprocess.run([exe], check=True)
