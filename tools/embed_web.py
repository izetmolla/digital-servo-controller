# Gzips the pages in web/ into a C++ header so one firmware upload ships the UI too.
import gzip
import os

Import("env")  # noqa: F821

PAGES = {"index.html": "kIndexPage", "wifi.html": "kWifiPage"}

src_dir = os.path.join(env.subst("$PROJECT_DIR"), "web")  # noqa: F821
out_dir = os.path.join(env.subst("$BUILD_DIR"), "web")  # noqa: F821
os.makedirs(out_dir, exist_ok=True)

lines = ["#pragma once", "#include <Arduino.h>", ""]
for name, symbol in PAGES.items():
    with open(os.path.join(src_dir, name), "rb") as f:
        data = gzip.compress(f.read(), compresslevel=9, mtime=0)
    lines.append(f"const uint8_t {symbol}[] PROGMEM = {{")
    for i in range(0, len(data), 24):
        lines.append("  " + ",".join(str(b) for b in data[i : i + 24]) + ",")
    lines.append("};")
    lines.append("")

content = "\n".join(lines)
out_path = os.path.join(out_dir, "web_assets.h")
old = None
if os.path.exists(out_path):
    with open(out_path) as f:
        old = f.read()
if old != content:
    with open(out_path, "w") as f:
        f.write(content)

env.Append(CPPPATH=[out_dir])  # noqa: F821
