#!/usr/bin/env python3
"""烧录 ESP32-C3 (LuatOS CORE, 原生 USB-Serial-JTAG) 的固件。

这块板的芯片 rev v0.3 在 esptool 默认分块下会丢包:
  - 加载 stub 时报 0107 Checksum error (ESP_RAM_BLOCK 0x1800)
  - --no-stub 写 flash 时报 0105 报文格式错误 (FLASH_WRITE_SIZE 0x400)
把写块降到 256 字节 + --no-stub + 不压缩后稳定通过并完成哈希校验。

用法: .venv/bin/python scripts/flash.py [--port /dev/cu.usbmodemXXXX]
"""

import glob
import os
import sys

import esptool
from esptool.loader import ESPLoader

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, ".pio", "build", "esp32c3")
WRITE_BLOCK = 0x100


def find_port(argv):
    if "--port" in argv:
        return argv[argv.index("--port") + 1]
    if os.environ.get("UPLOAD_PORT"):
        return os.environ["UPLOAD_PORT"]
    patterns = [
        "/dev/cu.usbmodem*",
        "/dev/cu.usbserial-*",
        "/dev/ttyACM*",
        "/dev/ttyUSB*",
    ]
    ports = sorted(p for pat in patterns for p in glob.glob(pat))
    if not ports:
        sys.exit("找不到串口: 确认 USB 线已连接, 或用 --port 指定")
    return ports[0]


def find_boot_app0():
    for pkg in sorted(glob.glob(os.path.expanduser("~/.platformio/packages/framework-arduinoespressif32*"))):
        path = os.path.join(pkg, "tools", "partitions", "boot_app0.bin")
        if os.path.exists(path):
            return path
    sys.exit("找不到 boot_app0.bin: 先运行一次 .venv/bin/pio run 安装 Arduino 框架")


def main():
    images = [
        ("0x0000", os.path.join(BUILD, "bootloader.bin")),
        ("0x8000", os.path.join(BUILD, "partitions.bin")),
        ("0xe000", find_boot_app0()),
        ("0x10000", os.path.join(BUILD, "firmware.bin")),
    ]
    for _, path in images:
        if not os.path.exists(path):
            sys.exit(f"缺少 {path}: 先运行 .venv/bin/pio run 编译")

    ESPLoader.FLASH_WRITE_SIZE = WRITE_BLOCK
    args = [
        "--no-stub",
        "--chip", "esp32c3",
        "--port", find_port(sys.argv[1:]),
        "--baud", "115200",
        "--before", "default-reset",
        "--after", "hard-reset",
        "write-flash",
        "--no-compress",
        "--flash-mode", "dio",
        "--flash-freq", "40m",
        "--flash-size", "2MB",
    ]
    for addr, path in images:
        args += [addr, path]
    return esptool.main(args)


if __name__ == "__main__":
    sys.exit(main())
