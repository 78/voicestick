#!/usr/bin/env python3
"""Commission successive VoiceStick boards on a dedicated Linux CH340 cable."""
import argparse
from dataclasses import dataclass
import datetime
import fcntl
import os
from pathlib import Path
import re
import secrets
import select
import shutil
import struct
import subprocess
import sys
import tempfile
import termios
import time
import zlib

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


def log(message):
    print(f"[{datetime.datetime.now():%H:%M:%S}] {message}", flush=True)


def find_tool():
    tool = shutil.which("sftool")
    if tool:
        return tool
    root = Path.home() / ".sifli/tools/sftool"
    if root.is_dir():
        candidates = sorted(root.glob("*/sftool"), reverse=True)
        for path in candidates:
            if os.access(path, os.X_OK):
                return str(path)
    return None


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
            if b"TXFIX=%u VS_CHECK " not in data:
                raise ValueError("App 缺少快速发送补丁的逐板产测应答，请重新构建")
        dest = directory / Path(relative).name
        dest.write_bytes(data)
        images.append(Image(dest, address, len(data), zlib.crc32(data)))
    return images


def adapter_present(port):
    tty = Path("/sys/class/tty") / port.resolve().name / "device"
    for parent in tty.resolve().parents:
        if (parent / "idVendor").is_file():
            return ((parent / "idVendor").read_text().strip() == "1a86" and
                    (parent / "idProduct").read_text().strip() == "7523")
    return False


def read_reply(fd, pattern, timeout):
    deadline = time.monotonic() + timeout
    data = b""
    while (remaining := deadline - time.monotonic()) > 0:
        if not select.select([fd], [], [], remaining)[0]:
            break
        chunk = os.read(fd, 4096)
        if not chunk:
            break
        data = data[-1024:] + chunk
        match = pattern.search(data)
        if match:
            return match
    return None


def check(port, images, last_uuid, expected_revision=None):
    nonce = secrets.token_hex(4)
    sizes = " ".join(str(image.length) for image in images)
    expected_values = [images[2].address, *(image.crc for image in images)]
    fd = os.open(port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    try:
        settings = termios.tcgetattr(fd)
        settings[:6] = [0, 0, termios.CS8 | termios.CLOCAL | termios.CREAD, 0,
                        termios.B1000000, termios.B1000000]
        termios.tcsetattr(fd, termios.TCSANOW, settings)
        termios.tcflush(fd, termios.TCIFLUSH)
        os.write(fd, f"\rvs_check {nonce} {sizes}\r".encode())
        pattern = re.compile(
            (rf"(?:VS_(WAIT|LAYOUT) {nonce}|VS_FAULT {nonce} imu|"
             rf"(?:TXFIX=(?P<fast_tx>[01]) )?VS_CHECK {nonce} (?P<board>A[01]) (?P<uuid>[0-9a-f-]{{36}}) "
             rf"(?P<values>[0-9a-fA-F]{{8}}(?: [0-9a-fA-F]{{8}}){{4}}))\r?\n").encode()
        )
        match = read_reply(fd, pattern, 2.0)
        if not match:
            return "silent", None
        if match[1] == b"WAIT":
            return "boot", None
        if match[1] == b"LAYOUT":
            return "layout", None
        if match[0].startswith(b"VS_FAULT"):
            return "imu_fault", None
        revision = match["board"].decode()
        uuid = match["uuid"].decode()
        values = [int(x, 16) for x in match["values"].decode().split()]
        if expected_revision and revision != expected_revision:
            return "wrong_revision", revision
        if values != expected_values:
            return "different", uuid
        if match["fast_tx"] != b"1":
            return "fast_tx_fault", uuid
        if uuid != last_uuid:
            os.write(fd, f"vs_pass {nonce}\r".encode())
            if not read_reply(fd, re.compile(rf"VS_PASS {nonce}\r?\n".encode()), 2.0):
                return "pass_pending", None
            log(f"{revision} {uuid} 四个镜像匹配，已确认快速发送补丁生效。看到暗绿色确认灯后可换板。")
        return "ok", uuid
    finally:
        os.close(fd)


def flash(tool, port, images):
    cmd = [tool, "-p", str(port), "-c", "SF32LB52", "-m", "nor",
           "--connect-attempts", "2", "write_flash", "--verify",
           *(f"{image.file}@{image.address:#x}" for image in images)]
    started = time.monotonic()
    try:
        result = subprocess.run(cmd, timeout=120)
    except subprocess.TimeoutExpired:
        log("本次烧录超过 120 秒，已停止 sftool。稍后将自动重试。")
        return False
    elapsed = time.monotonic() - started
    if result.returncode != 0:
        log(f"握手或写入未完成，sftool 退出码 {result.returncode}（用时 {elapsed:.1f} 秒）。稍后重试。")
        return False
    log(f"四个镜像写入并校验完成（用时 {elapsed:.1f} 秒），正在等待 App 启动并核对…")
    return True


def run(args, tool, images):
    owner_check = shutil.which("fuser")
    last_uuid = None
    verify_deadline = None
    missing = False
    last_busy = ""
    last_status = None
    verification = {
        "silent": "串口暂未收到 App 的 vs_check 回复",
        "boot": "App 已应答 VS_WAIT，正在等待 BLE、板型或显示就绪",
        "pass_pending": "四个镜像已匹配，正在等待 vs_pass 确认",
        "layout": "App 应答 VS_LAYOUT，分区布局与当前镜像不一致",
        "different": "检测到板上镜像 CRC 与当前构建不一致",
    }
    log(f"监听 {args.port}。接好新板后将自动烧录，看到暗绿色确认灯即可换板（Ctrl+C 结束）。")
    while True:
        try:
            if not adapter_present(args.port):
                if not missing:
                    log(f"等待 CH340（1a86:7523）出现在 {args.port}。")
                    missing = True
                last_uuid = None
                verify_deadline = None
                last_status = None
                time.sleep(0.5)
                continue
            missing = False
            if owner_check:
                owners = subprocess.run([owner_check, str(args.port)], capture_output=True,
                                        text=True).stdout.strip()
                if owners:
                    if owners != last_busy:
                        log(f"{args.port} 正被其他进程占用（PID {owners}），等待释放…")
                        last_busy = owners
                    time.sleep(1)
                    continue
                last_busy = ""
            state, detail = check(args.port, images, last_uuid, args.expect)
            if state == "fast_tx_fault":
                message = f"{detail} 未确认快速发送补丁生效，禁止放行。请隔离此板并核对芯片修订版。"
                if args.once:
                    raise SystemExit(message)
                if last_status != message:
                    log(message)
                last_status = message
                last_uuid = None
                verify_deadline = None
                time.sleep(2)
                continue
            if state == "imu_fault":
                log("已识别 A1，但 BMI270 初始化失败。请检查传感器和供电后换板。")
                verify_deadline = None
                time.sleep(2)
                continue
            if state == "wrong_revision":
                log(f"工位预期 {args.expect}，设备识别为 {detail}，请检查板型。")
                verify_deadline = None
                time.sleep(2)
                continue
            if state == "ok":
                last_uuid = detail
                verify_deadline = None
                last_status = None
                if args.once:
                    return
            elif verify_deadline is not None:
                if state in ("different", "layout"):
                    verify_deadline = None
                    last_status = None
                    continue
                if state != last_status:
                    log(verification[state])
                    last_status = state
                if time.monotonic() >= verify_deadline:
                    log(f"仍待确认：{verification[state]}。可给板子重新上电或直接换下一块板，工位将继续监测。")
                    verify_deadline = None
                    last_status = None
            elif state not in ("boot", "pass_pending"):
                last_uuid = None
                log("开始与 SF32LB52 握手。若未响应，可在握手期间重新上电。")
                if flash(tool, args.port, images):
                    last_status = None
                    verify_deadline = time.monotonic() + 25
        except (OSError, termios.error, subprocess.TimeoutExpired) as exc:
            log(f"串口暂不可用：{exc}")
        time.sleep(0.8)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=Path, default=Path("/dev/ttyUSB0"))
    parser.add_argument("--build", type=Path, default=DEFAULT_BUILD)
    parser.add_argument("--expect", choices=("A0", "A1"), help="校验产测板型")
    parser.add_argument("--once", action="store_true", help="验证首块成功后退出")
    args = parser.parse_args()
    tool = find_tool()
    if not tool:
        parser.exit(2, "找不到 sftool，请先安装或激活 SiFli SDK。\n")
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
        log("烧录程序已停止。")
        sys.exit(130)
