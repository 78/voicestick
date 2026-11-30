#!/usr/bin/env python3
"""Commission successive VoiceStick boards on a dedicated Linux CH340 cable."""
import argparse
from dataclasses import dataclass
import fcntl
import os
from pathlib import Path
import re
import secrets
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import zlib

import serial

PROJECT = Path(__file__).resolve().parents[1] / "app/project"
DEFAULT_BUILD = PROJECT / "build_sf32lb52-lcd_n16r8_hcpu"
# Program the table last so a factory restart uses the matching binaries.
REGIONS = (
    ("bootloader/bootloader.bin", "VOICESTICK_BOOT_STORAGE"),
    ("dfu/dfu.bin", "DFU_V2_LOADER"),
    ("main.bin", "HCPU_FLASH_CODE"),
    ("ftab/ftab.bin", "FLASH_TABLE"),
)


@dataclass(frozen=True)
class Image:
    file: Path
    address: int
    length: int
    crc: int


def snapshot(build, directory):
    header = (build / "ptab.h").read_text()
    layout = {name: int(number, 16) for name, number in re.findall(
        r"^#define\s+(\w+)\s+\((0x[0-9a-fA-F]+)\)\s*$", header, re.MULTILINE)}
    downloads = {path: int(address, 16) for path, address in re.findall(
        r"^loadbin (\S+) (0x[0-9a-fA-F]+)\s*$", (build / "download.jlink").read_text(), re.MULTILINE)}
    images = []
    for relative, region in REGIONS:
        address = layout[region + "_START_ADDR"]
        limit = layout[region + "_SIZE"]
        if downloads.get(relative) != address or not 0x12000000 <= address < address + limit <= 0x12800000:
            raise ValueError(f"{relative} 下载地址与 NOR 分区不符")
        if region == "DFU_V2_LOADER":
            limit -= 4096
        data = (build / relative).read_bytes()
        if not 0 < len(data) <= limit:
            raise ValueError(f"{relative} 超出 {region} 分区")
        if region == "HCPU_FLASH_CODE":
            stack, reset = struct.unpack_from("<II", data)
            if stack >> 24 != 0x20 or not reset & 1 or not address <= reset - 1 < address + len(data):
                raise ValueError("App 的复位向量与本次构建分区不符")
            if b"VS_CHECK " not in data:
                raise ValueError("App 缺少产测应答，请重新构建")
        dest = directory / Path(relative).name
        dest.write_bytes(data)
        images.append(Image(dest, address, len(data), zlib.crc32(data)))
    return images


def adapter_present(port):
    tty = Path("/sys/class/tty") / port.resolve().name / "device"
    for parent in tty.resolve().parents:
        if (parent / "idVendor").exists():
            return ((parent / "idVendor").read_text().strip() == "1a86" and
                    (parent / "idProduct").read_text().strip() == "7523")
    return False


def check(port, images, last_uuid, expected_revision=None):
    nonce = secrets.token_hex(4)
    with serial.Serial(port=None, baudrate=1000000, timeout=.1, write_timeout=.5,
                       exclusive=True) as uart:
        uart.rts = uart.dtr = False
        uart.port = str(port)
        uart.open()
        uart.reset_input_buffer()
        sizes = " ".join(str(image.length) for image in images)
        uart.write(f"\rvs_check {nonce} {sizes}\r".encode())
        deadline = time.monotonic() + 1.8
        while time.monotonic() < deadline:
            line = uart.readline(512).decode("ascii", errors="ignore").strip()
            if line == f"VS_WAIT {nonce}":
                return "boot", None
            if line == f"VS_FAULT {nonce} imu":
                raise SystemExit("已识别 A1，但 BMI270 初始化失败。请检查传感器和供电。")
            if line == f"VS_LAYOUT {nonce}":
                return "different", None
            result = re.fullmatch(rf"VS_CHECK {nonce} (A[01]) ([a-f0-9-]{{36}}) "
                                  r"([0-9a-fA-F]{8}(?: [0-9a-fA-F]{8}){4})", line)
            if not result:
                continue
            revision, uuid, values = result.groups()
            if expected_revision and revision != expected_revision:
                raise SystemExit(f"工位预期 {expected_revision}，设备识别为 {revision}，请检查板型。")
            if [int(x, 16) for x in values.split()] != [images[2].address, *(i.crc for i in images)]:
                return "different", uuid
            if uuid != last_uuid:
                uart.write(f"vs_pass {nonce}\r".encode())
                end = time.monotonic() + 1
                while time.monotonic() < end:
                    if uart.readline(256).strip() == f"VS_PASS {nonce}".encode():
                        print(f"{revision} {uuid} 四个镜像匹配，已启动。可换板。", flush=True)
                        break
                else:
                    return "boot", None
            return "ok", uuid
    return "silent", None


def run(args, tool, images):
    owner_check = shutil.which("fuser")
    last_uuid = None
    awaiting_boot = False
    deadline = time.monotonic()
    print(f"监听 {args.port}。板子单独供电，看到暗绿色确认灯后可换板。", flush=True)
    while True:
        try:
            if not adapter_present(args.port):
                last_uuid = None
                awaiting_boot = False
                time.sleep(.5)
                continue
            if owner_check and subprocess.run([owner_check, "-s", str(args.port)]).returncode == 0:
                time.sleep(1)
                continue
            state, uuid = check(args.port, images, last_uuid, args.expect)
            if state == "ok":
                last_uuid = uuid
                awaiting_boot = False
                if args.once:
                    return
            elif awaiting_boot:
                if time.monotonic() > deadline:
                    # Silence on a permanently connected adapter cannot identify the next PCB.
                    raise SystemExit("写入已完成，但未能验证 App 启动。请检查目标板并重新运行工位程序。")
            elif state != "boot":
                last_uuid = None
                print("正在与 SF32LB52 握手。若板子未响应，可在握手期间重新上电。", flush=True)
                cmd = [tool, "-p", str(args.port), "-c", "SF32LB52", "-m", "nor",
                       "--connect-attempts", "2", "write_flash", "--verify",
                       *(f"{i.file}@{i.address:#x}" for i in images)]
                result = subprocess.run(cmd, timeout=120)
                if result.returncode == 0:
                    awaiting_boot = True
                    deadline = time.monotonic() + 25
                else:
                    print(f"握手或写入未完成，sftool 退出码 {result.returncode}。", flush=True)
        except (OSError, serial.SerialException, subprocess.TimeoutExpired) as exc:
            print(f"串口暂不可用：{exc}", flush=True)
        time.sleep(.8)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=Path, default=Path("/dev/ttyUSB0"))
    parser.add_argument("--build", type=Path, default=DEFAULT_BUILD)
    parser.add_argument("--expect", choices=("A0", "A1"), help="校验产测板型")
    parser.add_argument("--once", action="store_true", help="验证首块成功后退出")
    args = parser.parse_args()
    tool = shutil.which("sftool")
    if not tool:
        parser.exit(2, "请先激活 SiFli SDK，使 sftool 在 PATH 中可用。\n")
    lockdir = Path(os.environ.get("XDG_RUNTIME_DIR") or Path.home() / ".cache")
    lockdir.mkdir(exist_ok=True, parents=True)
    with (lockdir / "voicestick-a0-provision.lock").open("a") as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            parser.exit(2, "已有 VoiceStick 工位程序在运行。\n")
        with tempfile.TemporaryDirectory(prefix="voicestick-images-") as directory:
            try:
                images = snapshot(args.build, Path(directory))
            except (OSError, KeyError, ValueError, struct.error) as exc:
                parser.exit(2, f"无法使用构建产物：{exc}\n")
            run(args, tool, images)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        sys.exit(130)
