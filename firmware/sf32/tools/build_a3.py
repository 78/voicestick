#!/usr/bin/env python3
"""Build the A3 8 MiB NOR variant or a legacy 2/4 MiB variant in isolation."""
import argparse
import json
import os
from pathlib import Path
import runpy
import shutil
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
BOARD = "sf32lb52-lcd_n16r8_hcpu"
BASE = 0x12000000

PROFILES = {
    8: {
        "capacity": 0x800000,
        "app": 0x100000,
        "slot": 0x300000,
        "overrides": {},
    },
    2: {
        "capacity": 0x200000,
        "app": 0x080000,
        "slot": 0x0C0000,
        "overrides": {
            "DFU_V2_LOADER": (0x00008000, 0x00060000),
            "VOICESTICK_BOOT_STORAGE": (0x00068000, 0x00010000),
            "KVDB_DFU_REGION": (0x00078000, 0x00004000),
            "KVDB_BLE_REGION": (0x0007C000, 0x00004000),
            "HCPU_FLASH_CODE": (0x00080000, 0x000C0000),
            "APP_SLOT_B": (0x00140000, 0x000C0000),
        },
    },
    4: {
        "capacity": 0x400000,
        "app": 0x100000,
        "slot": 0x180000,
        "overrides": {
            "HCPU_FLASH_CODE": (0x00100000, 0x00180000),
            "APP_SLOT_B": (0x00280000, 0x00180000),
        },
    },
}


def a3_layout(table, size_mb):
    prof = PROFILES[size_mb]
    capacity = prof["capacity"]
    flash, = (m for m in table if m["mem"] == "flash2")
    if int(flash["base"], 0) != BASE:
        raise ValueError("Unexpected SF32 NOR base")
    for tag, (offset, max_size) in prof["overrides"].items():
        region, = (r for r in flash["regions"] if tag in r.get("tags", []))
        region.update(offset=f"0x{offset:08X}", max_size=f"0x{max_size:08X}")
    for r in flash["regions"]:
        if int(r["offset"], 0) + int(r["max_size"], 0) > capacity:
            raise ValueError(f"A3 flash overflow: {r}")
    return table


def stage(dest, size_mb, imu_rail=None):
    prof = PROFILES[size_mb]
    capacity = prof["capacity"]
    # A private tree also isolates SDK-generated source, partition headers and tools.
    target = dest / "sf32"
    for d in ("app", "ble", "loader", "bootloader", "common", "tools"):
        shutil.copytree(ROOT / d, target / d, ignore=shutil.ignore_patterns(
            "build_*", "__pycache__", ".sconsign.dblite", "imu-axis-test"))
    shutil.copytree(ROOT.parent / "common", dest / "common")
    shutil.copy2(ROOT.parent / "version.txt", dest)
    project = target / "app/project"
    # Production 8 MiB uses the same PA33 auto-detection as a normal SDK build.
    if imu_rail or size_mb != 8:
        rail = imu_rail or "vout2"
        if rail not in ("vout1", "vout2"):
            raise ValueError(f"Unknown IMU rail: {rail}")
        with (target / "app/src/board_power.h").open("a") as header:
            header.write(f"\n#define VS_FIXED_A3_{rail.upper()} 1\n")
    ptab = project / BOARD / "ptab.json"
    table = a3_layout(json.loads(ptab.read_text()), size_mb)
    ptab.write_text(json.dumps(table, indent=4) + "\n")
    for part in ("app", "loader"):
        conf = target / part / "project/proj.conf"
        with conf.open("a") as f:
            f.write(f"\nCONFIG_BSP_QSPI2_MEM_SIZE={size_mb}\n")
    # Refuse to build if an upstream change invalidates this isolated variant.
    def change(file, old, new):
        path = target / file
        s = path.read_text()
        if s.count(old) != 1:
            raise ValueError(f"Review A3 port of {file}: expected exactly one {old!r}")
        path.write_text(s.replace(old, new))
    end_hex = f"0x{BASE + capacity:08X}"
    for filename in ("common/flash_layout.h", "tools/update_usb.py", "tools/provision.py"):
        change(filename, "0x12800000", end_hex)
    change("loader/project/install.c", "8u * 1024 * 1024", "VS_END - VS_NOR")
    change("loader/project/install.c", "8 MiB NOR", f"{size_mb} MiB NOR")
    change("loader/project/flash_write.c", "LIMIT = 0x800000u", "LIMIT = VS_END - VS_NOR")
    change("loader/project/cdc-identity.patch", "8MiB", f"{size_mb}MiB")
    change("tools/layout.py", "base + 0x800000", f"base + 0x{capacity:x}")
    change("tools/write_flash.py", "FLASH_SIZE = 8 *", f"FLASH_SIZE = {size_mb} *")
    change("tools/write_flash.py", "8 MiB NOR", f"{size_mb} MiB NOR")
    return project


def verify(project, size_mb):
    prof = PROFILES[size_mb]
    capacity, app_off, slot = prof["capacity"], prof["app"], prof["slot"]
    build = project / ("build_" + BOARD)
    for path in (build / "rtconfig.h", build / "dfu/rtconfig.h"):
        if f"#define BSP_QSPI2_MEM_SIZE {size_mb}" not in path.read_text().splitlines():
            raise ValueError(f"Wrong MPI2 capacity in {path}")
    table = json.loads((project / BOARD / "ptab.json").read_text())
    # Verify with the staged tools, not the production 8 MiB tools.
    tools = project.parents[1] / "tools"
    layout = runpy.run_path(str(tools / "layout.py"))
    desc = layout["encode"](table)
    offset = layout["OFFSET"]
    ftab = (build / "ftab/ftab.bin").read_bytes()
    if ftab[offset:] != desc or struct.unpack_from("<II", ftab, 4 + 16*4) != (BASE + app_off, slot):
        raise ValueError("A3 boot table / descriptor mismatch")
    for filename, kind in (("main.bin", "app"), ("dfu/dfu.bin", "loader")):
        data = (build / filename).read_bytes()
        tag = struct.pack("<20s4I", f"VS-SF32-{kind}-v1".encode(),
                          BASE + app_off, slot, BASE + app_off + slot, slot)
        if tag not in data:
            raise ValueError(f"Wrong layout in {filename}")
    if f"{size_mb}MiB".encode() not in (build / "dfu/dfu.bin").read_bytes():
        raise ValueError("USB loader reports the wrong capacity")
    snapshot = runpy.run_path(str(tools / "provision.py"))["snapshot"]
    with tempfile.TemporaryDirectory() as tmp:
        images = snapshot(build, Path(tmp))
        for image in images:
            if image.address + image.length > BASE + capacity:
                raise ValueError("Image out of range")
            print(f"{image.file.name}: {image.length} bytes at {image.address:#x}")
    header = (project.parent / "src/board_power.h").read_text()
    rail = "VOUT2" if "#define VS_FIXED_A3_VOUT2" in header else "VOUT1"
    auto = "#define VS_FIXED_A3_" not in header
    print(f"A3 BMI270 supply: {rail}")
    report = {"board": "A2.x / A3 R11" if auto else "A3",
              "board_id": "PA33 low = A3" if auto else "fixed", "imu_rail": rail, "nor_bytes": capacity, "slot_bytes": slot,
              "app_base": hex(BASE + app_off), "ble_stage_base": hex(BASE + app_off + slot),
              "end_exclusive": hex(BASE + capacity),
              "images": {i.file.name: {"address": hex(i.address), "bytes": i.length,
                                       "crc32": f"{i.crc:08x}"} for i in images}}
    (build / f"A3-{size_mb}MB.json").write_text(json.dumps(report, indent=2) + "\n")
    print(f"A3 {size_mb} MiB NOR verified: {slot} bytes per slot, exclusive end {BASE+capacity:#x}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--size", type=int, choices=sorted(PROFILES), default=8,
                        help="External NOR Flash size in MiB (default: 8 for P25Q64SH)")
    parser.add_argument("--imu-rail", choices=("vout1", "vout2"),
                        help="Force A3 only for unstrapped prototypes. Default 8 MiB auto-detects A2.x / A3 R11.")
    args = parser.parse_args()
    if not os.environ.get("SIFLI_SDK"):
        raise SystemExit("Source SiFli-SDK/export.sh first")
    out = ROOT / f"build_a3_{args.size}mb"
    out.mkdir(exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="run-", dir=out))
    print(f"A3 {args.size} MiB staging directory: {work}", flush=True)
    project = stage(work, args.size, args.imu_rail)
    subprocess.run(["scons", "--board=" + BOARD, "-j8"], cwd=project, check=True)
    verify(project, args.size)
    print(project / ("build_" + BOARD))
