#!/usr/bin/env python3
"""Stage an SF32 desktop OTA manifest and a UART commissioning kit for release."""
import argparse
from hashlib import sha256
import json
from pathlib import Path
import tempfile
from zipfile import ZipFile, ZIP_DEFLATED

from provision import DEFAULT_BUILD, REGIONS, snapshot
from update_usb import candidate

FIRMWARE = Path(__file__).resolve().parents[2]
HARDWARE = "voicestick_sf32"


def package(build, out, public_base):
    version = (FIRMWARE / "version.txt").read_text().strip()
    prefix = "voicestick-firmware-sf32"
    out.mkdir(parents=True, exist_ok=True)
    ota = out / f"{prefix}-ota-{version}.bin"
    kit = out / f"{prefix}-factory-{version}.zip"
    with tempfile.TemporaryDirectory() as directory:
        images = snapshot(build, Path(directory))
        data = images[2].file.read_bytes()
        candidate(data)
        if f'"firmware_version":"{version}"'.encode() not in data:
            raise ValueError("构建的固件版本与 firmware/version.txt 不一致")
        if b"VS-SF32-loader-v1" not in images[1].file.read_bytes():
            raise ValueError("构建的 loader 不支持 BLE 安装")
        ota.write_bytes(data)
        with ZipFile(kit, "w", ZIP_DEFLATED) as bundle:
            for (relative, _), image in zip(REGIONS, images):
                bundle.write(image.file, f"images/{relative}")
            for name in ("download.jlink", "ptab.h"):
                bundle.write(build / name, f"images/{name}")
            bundle.write(Path(__file__).with_name("provision.py"), "provision.py")
            bundle.writestr("README.txt", "激活 SiFli SDK v2.5.2 后运行\n"
                            "python provision.py --build images --port /dev/ttyUSB0\n"
                            "串口 RX 接 TP1、TX 接 TP2、GND 接 TP3，目标板单独供电。\n")
    for path in (ota, kit):
        path.with_suffix(path.suffix + ".sha256").write_text(
            f"{sha256(path.read_bytes()).hexdigest()}  {path.name}\n")
    manifest = {
        "hardware": HARDWARE, "version": version,
        "minimum_app_versions": json.loads((FIRMWARE / "minimum-app-versions.json").read_text()),
        "ota_url": f"{public_base.rstrip('/')}/{HARDWARE}/{version}/{ota.name}",
        "ota_sha256": sha256(data).hexdigest(), "ota_size": len(data),
    }
    (out / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, default=DEFAULT_BUILD)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--public-base", required=True, help="URL ending at the firmwares directory")
    args = parser.parse_args()
    package(args.build, args.out, args.public_base)
