#!/usr/bin/env python3
"""Write index.json, the list of firmware on the MeshTender firmware host.

The per-environment manifests (<channel>/<env>.json) only describe the newest
build, in the shape the firmware's `ota update` expects. This index is for the
MeshTender web UI: every environment on every channel, every build still on
the host, and the full image a browser flasher writes over USB.

It scans the publish root rather than the build output, so builds published
earlier (and still on the host) are listed too. A channel is any directory
that holds <env>.json manifests; "v" is stable and "beta/v" is beta.

  python3 scripts/meshtender_index.py --root /path/to/host/root \\
      --base-url https://firmware.meshtender.com

Output (written atomically to <root>/index.json):
  {
    "schema": 1,
    "generatedAt": "2026-11-22T21:00:00Z",
    "channels": [
      {
        "name": "stable", "path": "v",
        "firmware": [
          {
            "env": "heltec_v4_room_server_observer_mqtt",
            "board": "Heltec v4", "role": "room_server",
            "chipFamily": "ESP32-S3",
            "latest": "v1.18.0.4313",
            "builds": [            # newest first
              {
                "version": "v1.18.0.4313", "baseVersion": "v1.18.0",
                "build": 4313, "hash": "fe351d9f",
                "publishedAt": "2026-11-22T16:47:00Z",
                "ota":  {"url": ..., "size": ..., "sha256": ...},
                "full": {"url": ..., "size": ..., "sha256": ..., "offset": 0}
              }
            ]
          }
        ]
      }
    ]
  }

`full` is the -merged.bin (bootloader + partition table + app) written at
offset 0, for first-time USB flashing; it is absent if the build had none.
`ota` is the app-only image that `ota update` downloads.

Stdlib only.
"""

from __future__ import annotations

import argparse
import datetime as dt
import hashlib
import json
import os
import re
import sys
from pathlib import Path

CHANNEL_NAMES = {"v": "stable", "beta/v": "beta"}

# esp_image_header_t.chip_id (byte 12), as esp-web-tools / esptool-js name them.
CHIP_FAMILIES = {
    0x0000: "ESP32",
    0x0002: "ESP32-S2",
    0x0005: "ESP32-C3",
    0x0009: "ESP32-S3",
    0x000C: "ESP32-C2",
    0x000D: "ESP32-C6",
    0x0010: "ESP32-H2",
}

ROLES = ("room_server", "repeater", "companion_radio_usb", "companion_radio_ble",
         "companion_radio_wifi", "companion_radio")

# <env>-v1.2.3[.N][-tag]-<hash>[-merged].bin, as written by build.sh.
IMAGE_RE = re.compile(
    r"^(?P<env>.+?)-(?P<version>v\d+\.\d+\.\d+(?:\.\d+)?)(?:-[a-z]+)*"
    r"-(?P<hash>[0-9a-f]{7,40})(?P<merged>-merged)?\.bin$"
)


def chip_family(app_image: Path) -> str | None:
    with app_image.open("rb") as f:
        header = f.read(16)
    if len(header) < 16 or header[0] != 0xE9:
        return None
    return CHIP_FAMILIES.get(int.from_bytes(header[12:14], "little"))


def describe_env(env: str) -> tuple[str, str | None]:
    """Split an env name like Heltec_v3_room_server_observer_mqtt into a board
    label ("Heltec v3") and a role ("room_server")."""
    name = re.sub(r"_observer_mqtt$", "", env)
    role = next((r for r in ROLES if name.lower().endswith("_" + r)), None)
    if role:
        name = name[: -(len(role) + 1)]
    board = name.replace("_", " ")
    return board[:1].upper() + board[1:], role


def file_entry(path: Path, base_url: str, root: Path) -> dict:
    digest = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            digest.update(chunk)
    rel = path.relative_to(root).as_posix()
    return {
        "url": f"{base_url}/{rel}",
        "size": path.stat().st_size,
        "sha256": digest.hexdigest(),
    }


def iso_utc(ts: float) -> str:
    return dt.datetime.fromtimestamp(ts, dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def scan_channel(channel_dir: Path, root: Path, base_url: str) -> list[dict]:
    images: dict[str, dict[tuple[str, str], dict[str, Path]]] = {}
    for path in channel_dir.glob("*.bin"):
        m = IMAGE_RE.match(path.name)
        if not m:
            print(f"warning: skipping {path.name}: unrecognised name", file=sys.stderr)
            continue
        kind = "full" if m["merged"] else "ota"
        images.setdefault(m["env"], {}).setdefault((m["version"], m["hash"]), {})[kind] = path

    firmware = []
    for manifest_path in sorted(channel_dir.glob("*.json")):
        manifest = json.loads(manifest_path.read_text())
        env = manifest_path.stem
        builds = []
        chip = None
        for (version, hash_), files in images.get(env, {}).items():
            if "ota" not in files:
                continue  # a merged image alone can't be offered over OTA
            chip = chip or chip_family(files["ota"])
            base, _, build = version.rpartition(".") if version.count(".") == 3 else (version, "", "")
            entry = {
                "version": version,
                "baseVersion": base,
                "build": int(build) if build else None,
                "hash": hash_,
                "publishedAt": iso_utc(files["ota"].stat().st_mtime),
                "ota": file_entry(files["ota"], base_url, root),
            }
            if "full" in files:
                entry["full"] = {**file_entry(files["full"], base_url, root), "offset": 0}
            builds.append(entry)
        if not builds:
            print(f"warning: {env}: manifest but no images", file=sys.stderr)
            continue
        builds.sort(key=lambda b: (b["baseVersion"], b["build"] or -1, b["publishedAt"]),
                    reverse=True)
        board, role = describe_env(env)
        firmware.append({
            "env": env,
            "board": board,
            "role": role,
            "chipFamily": chip,
            "latest": manifest.get("version"),
            "builds": builds,
        })
    return firmware


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--root", type=Path, required=True, help="firmware host's document root")
    ap.add_argument("--base-url", required=True, help="URL that serves --root")
    args = ap.parse_args(argv)
    root = args.root.resolve()
    base_url = args.base_url.rstrip("/")

    channel_dirs = sorted({p.parent for p in root.rglob("*.json") if p.parent != root})
    channels = []
    for channel_dir in channel_dirs:
        path = channel_dir.relative_to(root).as_posix()
        firmware = scan_channel(channel_dir, root, base_url)
        if firmware:
            channels.append({"name": CHANNEL_NAMES.get(path, path), "path": path,
                             "firmware": firmware})

    index = {
        "schema": 1,
        "generatedAt": iso_utc(dt.datetime.now(dt.timezone.utc).timestamp()),
        "channels": channels,
    }
    out = root / "index.json"
    tmp = root / ".index.json.tmp"
    tmp.write_text(json.dumps(index, indent=2) + "\n")
    os.replace(tmp, out)
    total = sum(len(f["builds"]) for c in channels for f in c["firmware"])
    print(f"wrote {out}: {len(channels)} channel(s), {total} build(s)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
