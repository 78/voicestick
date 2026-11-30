#!/usr/bin/env python3
"""Update the running VoiceStick application through its native USB-C port."""
import argparse
import importlib.util
import os
from pathlib import Path
import struct
import tempfile
import time
import zlib

import serial
from serial.tools import list_ports

BUILD = Path(__file__).resolve().parents[1] / "app/project/build_sf32lb52-lcd_n16r8_hcpu"
APP_NAMES = ("VoiceStick", "VoiceStick A0 Recorder")
LOADER = "VoiceStick Updater"
LEGACY_LOADER = "DFU V2 OTA"


def candidate(data):
    tag = b"VS-SF32-app-v1".ljust(20, b"\0")
    pos = data.find(tag)
    if pos < 0 or pos % 4 or pos + 36 > len(data):
        raise ValueError("镜像缺少 VoiceStick SF32 布局标识")
    base, limit, staging, staging_limit = struct.unpack_from("<4I", data, pos + 20)
    sp, pc = struct.unpack_from("<II", data)
    if not (min(base, staging) >= 0x12000000 and max(base + limit, staging + staging_limit) <= 0x12800000
            and (base + limit <= staging or staging + staging_limit <= base)
            and len(data) <= min(limit, staging_limit) and 0x20000000 < sp <= 0x20080000
            and sp % 8 == 0 and pc % 2 and base <= pc - 1 < base + len(data)):
        raise ValueError("固件向量或分区地址无效")
    return base, limit


def ports():
    return [p for p in list_ports.comports() if (p.vid, p.pid) == (0x38f4, 1) and p.location]


def wait_port(location, *products):
    end = time.monotonic() + 20
    while time.monotonic() < end:
        for p in ports():
            if p.location == location and p.product in products and os.access(p.device, os.R_OK | os.W_OK):
                return p.device
        time.sleep(.15)
    raise RuntimeError(f"未在 USB {location} 等到 {' / '.join(products)}")


def query(port, command, length):
    with serial.Serial(port, 115200, timeout=2, write_timeout=2, exclusive=True) as dev:
        dev.reset_input_buffer()
        dev.write(command)
        return dev.read(length)


def app_port(selected=None):
    matches = [p for p in ports() if p.product in APP_NAMES and
               (selected is None or os.path.realpath(p.device) == os.path.realpath(selected))]
    if not matches:
        raise ValueError("未找到运行 VoiceStick 应用的 USB 串口")
    if len(matches) > 1:
        raise ValueError("检测到多块板，请通过 --port 指定其中一块")
    return matches[0]


def update(selected, data, sdk):
    base, limit = candidate(data)
    port = app_port(selected)
    info = query(port.device, b"APP?", 16)
    if len(info) != 16 or info[:12] != struct.pack("<4sII", b"VSF1", base, limit):
        raise ValueError("运行分区与镜像不匹配，请用 UART 安装同一套完整镜像")
    if query(port.device, bytes.fromhex("aa55df00"), 4) != bytes.fromhex("aa55df01"):
        raise RuntimeError("应用未确认切换 DFU")
    device = wait_port(port.location, LOADER, LEGACY_LOADER)
    mapping = query(device, b"PART", 56)
    expected = data[data.index(b"VS-SF32-app-v1".ljust(20, b"\0")) + 20:][:16]
    if mapping:
        if len(mapping) != 56 or mapping[40:] != expected:
            raise RuntimeError("Loader layout does not match the application")
    elif expected != struct.pack("<4I", 0x12100000, 0x300000, 0x12400000, 0x300000):
        raise RuntimeError("Unknown legacy loader layout")
    loader = sdk.DfuV2CdcTool(device)
    with tempfile.TemporaryDirectory(prefix="voicestick-usb-") as tmp:
        image = Path(tmp) / "main.bin"
        image.write_bytes(data)
        loader.open()
        try:
            if not loader.ping():
                raise RuntimeError("USB loader 未应答")
            loader.upload_firmware(image, base)
            loader.trans_end()
            loader.reboot()
        except sdk.DfuV2Error as exc:
            raise RuntimeError(f"loader 传输失败：{exc}") from exc
        finally:
            # The USB device can disappear between the reboot ACK and dropping DTR.
            try:
                loader.close()
            except (serial.SerialException, OSError):
                pass
    runtime = wait_port(port.location, *APP_NAMES)
    reply = query(runtime, struct.pack("<4sI", b"IMG?", len(data)), 12)
    if len(reply) != 12 or reply[:8] != struct.pack("<4sI", b"VSC1", zlib.crc32(data)):
        raise RuntimeError("应用已枚举，但运行镜像 CRC 未验证")
    staged = struct.unpack_from("<I", reply, 8)[0]
    print(f"{runtime} 已启动。运行镜像 CRC32 {zlib.crc32(data):08x}，"
          f"板载 loader {'支持' if staged else '尚未支持'}蓝牙升级。")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", help="应用串口，默认自动选择唯一连接的 VoiceStick")
    parser.add_argument("--firmware", type=Path, default=BUILD / "main.bin")
    args = parser.parse_args()
    try:
        path = Path(os.environ["SIFLI_SDK"]) / "example/dfu_v2/cdc/app/dfu_v2_cdc_tool.py"
        spec = importlib.util.spec_from_file_location("sifli_cdc", path)
        sdk = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(sdk)
        update(args.port, args.firmware.read_bytes(), sdk)
    except (OSError, ValueError, RuntimeError, KeyError, serial.SerialException) as exc:
        parser.exit(1, f"USB 升级失败：{exc}\n")


if __name__ == "__main__":
    main()
