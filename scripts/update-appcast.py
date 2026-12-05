#!/usr/bin/env python3
import argparse
import email.utils
import html
import re
import sys
import xml.etree.ElementTree as ET
from datetime import datetime, timezone
from pathlib import Path


SPARKLE_NAMESPACE = "http://www.andymatuschak.org/xml-namespaces/sparkle"
VOICESTICK_NAMESPACE = "https://78.github.io/voicestick/appcast"

ET.register_namespace("sparkle", SPARKLE_NAMESPACE)
ET.register_namespace("voicestick", VOICESTICK_NAMESPACE)


def existing_platform_item(path: Path, platform: str) -> str:
    try:
        feed = ET.parse(path)
    except (FileNotFoundError, ET.ParseError):
        return ""
    for item in feed.findall("./channel/item"):
        if any(enclosure.get(f"{{{SPARKLE_NAMESPACE}}}os") == platform for enclosure in item.findall("enclosure")):
            return "    " + ET.tostring(item, encoding="unicode").rstrip() + "\n"
    return ""


def release_notes_html(notes: str, default: str) -> str:
    return "".join(f"<li>{html.escape(line)}</li>" for line in notes.splitlines() if line.strip()) or default


def main() -> None:
    parser = argparse.ArgumentParser(description="Write the shared VoiceStick appcast.")
    parser.add_argument("--version", required=True)
    parser.add_argument("--zip-url", required=True)
    parser.add_argument("--signature", required=True)
    parser.add_argument("--length", required=True, type=int)
    parser.add_argument("--msi-url")
    parser.add_argument("--msi-length", type=int)
    parser.add_argument("--msi-version")
    parser.add_argument("--msi-release-notes")
    parser.add_argument("--deb-url")
    parser.add_argument("--deb-length", type=int)
    parser.add_argument("--deb-version")
    parser.add_argument("--deb-sha256")
    parser.add_argument("--output", default="website/public/appcast.xml")
    parser.add_argument("--release-notes", default="VoiceStick macOS release.")
    args = parser.parse_args()

    if args.length <= 0:
        sys.exit("Error: --length must be greater than 0 for Sparkle updates.")
    if "REPLACE_WITH" in args.signature or not args.signature.strip():
        sys.exit("Error: --signature must be a real Sparkle EdDSA signature.")
    if args.msi_url and (not args.msi_length or args.msi_length <= 0):
        sys.exit("Error: --msi-length must be greater than 0 when --msi-url is set.")
    deb_args = (args.deb_url, args.deb_length, args.deb_version, args.deb_sha256)
    if any(value is not None for value in deb_args) and not (
        args.deb_url
        and args.deb_length is not None
        and 0 < args.deb_length <= 64 * 1024 * 1024
        and re.fullmatch(r"(?:[0-9]{1,9}\.){2}[0-9]{1,9}", args.deb_version or "")
        and re.fullmatch(r"[0-9a-f]{64}", args.deb_sha256 or "")
    ):
        sys.exit("Error: provide a Debian package URL, size, stable version, and SHA-256 together.")

    notes = release_notes_html(args.release_notes, "<li>VoiceStick macOS release.</li>")

    pub_date = email.utils.format_datetime(datetime.now(timezone.utc))
    output_path = Path(args.output)
    windows_item = ""
    if args.msi_url and args.msi_length:
        windows_version = html.escape(args.msi_version or args.version)
        windows_notes = release_notes_html(
            args.msi_release_notes if args.msi_release_notes is not None else args.release_notes,
            "<li>VoiceStick Windows release.</li>",
        )
        windows_item = f"""    <item>
      <title>Version {windows_version}</title>
      <description><![CDATA[
        <ul>
          {windows_notes}
        </ul>
      ]]></description>
      <pubDate>{pub_date}</pubDate>
      <enclosure
        url="{html.escape(args.msi_url)}"
        sparkle:os="windows"
        sparkle:version="{windows_version}"
        sparkle:shortVersionString="{windows_version}"
        sparkle:installerArguments="/qb!+ /norestart VOICESTICK_RELAUNCH=1"
        length="{args.msi_length}"
        type="application/octet-stream"
      />
    </item>
"""
    else:
        windows_item = existing_platform_item(output_path, "windows")

    if args.deb_url:
        linux_item = f"""    <item>
      <title>Version {args.deb_version}</title>
      <pubDate>{pub_date}</pubDate>
      <enclosure
        url="{html.escape(args.deb_url)}"
        sparkle:os="linux"
        sparkle:version="{args.deb_version}"
        sparkle:shortVersionString="{args.deb_version}"
        voicestick:sha256="{args.deb_sha256}"
        length="{args.deb_length}"
        type="application/vnd.debian.binary-package"
      />
    </item>
"""
    else:
        linux_item = existing_platform_item(output_path, "linux")

    content = f"""<?xml version="1.0" encoding="utf-8"?>
<rss version="2.0" xmlns:sparkle="{SPARKLE_NAMESPACE}" xmlns:voicestick="{VOICESTICK_NAMESPACE}">
  <channel>
    <title>VoiceStick</title>
    <link>https://78.github.io/voicestick/appcast.xml</link>
    <description>VoiceStick app updates</description>
    <language>zh-CN</language>
{windows_item}    <item>
      <title>Version {html.escape(args.version)}</title>
      <description><![CDATA[
        <ul>
          {notes}
        </ul>
      ]]></description>
      <pubDate>{pub_date}</pubDate>
      <sparkle:minimumSystemVersion>12.0</sparkle:minimumSystemVersion>
      <enclosure
        url="{html.escape(args.zip_url)}"
        sparkle:os="macos"
        sparkle:version="{html.escape(args.version)}"
        sparkle:shortVersionString="{html.escape(args.version)}"
        sparkle:edSignature="{html.escape(args.signature)}"
        length="{args.length}"
        type="application/octet-stream"
      />
    </item>
{linux_item}  </channel>
</rss>
"""
    output_path.write_text(content, encoding="utf-8")


if __name__ == "__main__":
    main()
