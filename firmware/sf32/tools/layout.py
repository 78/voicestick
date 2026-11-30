"""Encode the VoiceStick layout stored in the last sector of the SF32 boot table."""
import json
import struct
import zlib
from pathlib import Path

OFFSET = 0x7000
ROLES = ("FLASH_TABLE", "DFU_V2_LOADER", "VOICESTICK_BOOT_STORAGE", "KVDB_DFU_REGION",
         "KVDB_BLE_REGION", "HCPU_FLASH_CODE", "APP_SLOT_B")


def encode(ptab):
    flash, = (mem for mem in ptab if mem["mem"] == "flash2")
    base = int(flash["base"], 0)
    entries = []
    for region in flash["regions"]:
        known = [i for i, tag in enumerate(ROLES, 1) if tag in region.get("tags", [])]
        role = known[0] if known else region["vs_role"]
        if not isinstance(role, int) or (not known and not 8 <= role <= 0xffffffff):
            raise ValueError("Additional partitions require a unique numeric vs_role >= 8")
        protected = role <= 3 or region.get("vs_read_only", False)
        start = base + int(region["offset"], 0)
        size = int(region["max_size"], 0)
        if not size or (start | size) % 4096 or not base <= start < start + size <= base + 0x800000:
            raise ValueError("Invalid flash region")
        if any(r == role or (start < a+n and a < start+size) for r, _, a, n in entries):
            raise ValueError("Duplicate role or overlapping flash regions")
        entries.append((role, int(protected), start, size))
    entries.sort()
    if [e[0] for e in entries[:7]] != list(range(1, 8)) or len(entries) > 32 or base != 0x12000000:
        raise ValueError("Invalid VoiceStick layout")
    body = struct.pack("<4sHH", b"VSM1", 1, len(entries))
    body += b"".join(struct.pack("<IIII", *e) for e in entries)
    return body + struct.pack("<I", zlib.crc32(body))


def embed(target, source, env):
    path = Path(str(target[0]))
    ftab = path.read_bytes()
    if len(ftab) > OFFSET:
        raise ValueError("SiFli boot table overlaps VoiceStick descriptor")
    layout = encode(json.loads(Path(env["PARTITION_TABLE"]).read_text()))
    path.write_bytes(ftab.ljust(OFFSET, b"\xff") + layout)
    return 0
