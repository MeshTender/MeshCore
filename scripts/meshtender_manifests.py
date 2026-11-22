#!/usr/bin/env python3
"""Write the per-environment OTA manifests for MeshTender observer builds.

Upstream generates these in agessaman's flasher repository; this is our own,
smaller version. For each environment it copies the build's app image
(<env>-<version>-<hash>.bin) and full image (-merged.bin) from build.sh's out/
directory into the publish directory and writes <env>.json, the manifest that
`ota check` / `ota update` fetch from <OTA_MANIFEST_BASE>/<env>.json.

Fields are the ones ESP32Board::otaFromManifestImpl reads:
  file         HTTPS URL of the app image to flash
  version      vX.Y.Z.BUILD, shown to the owner
  baseVersion  vX.Y.Z; builds only compare within the same base
  build        our build counter
  hash         short commit hash
  partSig      partition-table signature (from build.sh's <env>.partsig); a
               device whose table differs refuses the OTA

  python3 scripts/meshtender_manifests.py --out-dir out --publish-dir out/meshtender/v \\
      --base-url https://firmware.meshtender.com/v --version v1.18.0 --build 12 \\
      --hash abc1234 Heltec_v3_room_server_observer_mqtt

Stdlib only.
"""

from __future__ import annotations

import argparse
import json
import os
import sys
from pathlib import Path


def find_app_image(out_dir: Path, env: str, hash_: str) -> Path:
    matches = [
        p
        for p in out_dir.glob(f"{env}-*-{hash_}.bin")
        if not p.name.endswith("-merged.bin")
    ]
    if len(matches) != 1:
        names = ", ".join(sorted(p.name for p in matches)) or "none"
        raise SystemExit(f"{env}: expected one app image in {out_dir}, found {names}")
    return matches[0]


def publish_bytes(dest: Path, data: bytes) -> None:
    """Write dest via a temp file and rename, so the host never serves a partial
    file (the publish dir may be the live document root on a network share)."""
    tmp = dest.with_name(f".{dest.name}.tmp")
    tmp.write_bytes(data)
    os.replace(tmp, dest)


def build_manifest(env: str, app_name: str, base_url: str, version: str, build: int,
                   hash_: str, part_sig: str) -> dict:
    manifest = {
        "variant": env,
        "file": f"{base_url.rstrip('/')}/{app_name}",
        "version": f"{version}.{build}",
        "baseVersion": version,
        "build": build,
        "hash": hash_,
    }
    if part_sig:
        manifest["partSig"] = part_sig
    return manifest


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--out-dir", type=Path, required=True)
    ap.add_argument("--publish-dir", type=Path, required=True)
    ap.add_argument("--base-url", required=True)
    ap.add_argument("--version", required=True)
    ap.add_argument("--build", type=int, required=True)
    ap.add_argument("--hash", required=True)
    ap.add_argument("envs", nargs="+")
    args = ap.parse_args(argv)

    if not args.base_url.startswith("https://"):
        raise SystemExit("--base-url must be https: `ota update` downloads over TLS")

    args.publish_dir.mkdir(parents=True, exist_ok=True)
    for env in args.envs:
        # Images before the manifest, so a device never reads a manifest whose
        # image isn't there yet.
        app = find_app_image(args.out_dir, env, args.hash)
        publish_bytes(args.publish_dir / app.name, app.read_bytes())
        merged = app.with_name(app.stem + "-merged.bin")
        if merged.exists():
            publish_bytes(args.publish_dir / merged.name, merged.read_bytes())

        partsig_file = args.out_dir / f"{env}.partsig"
        part_sig = partsig_file.read_text().strip() if partsig_file.exists() else ""
        if not part_sig:
            print(f"warning: {env}: no partition signature; devices will skip that check",
                  file=sys.stderr)

        manifest = build_manifest(env, app.name, args.base_url, args.version, args.build,
                                  args.hash, part_sig)
        publish_bytes(args.publish_dir / f"{env}.json",
                      (json.dumps(manifest, indent=2) + "\n").encode())
        print(f"{env}: {manifest['version']} -> {args.publish_dir / (env + '.json')}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
