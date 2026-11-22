#!/usr/bin/env bash
# Build MeshTender observer firmware and its OTA manifests.
#
#   scripts/meshtender_build.sh [--beta]                  # release: every board
#   scripts/meshtender_build.sh --variant ENV [--variant ENV ...]  # local test
#   MISE_ENV=dev scripts/meshtender_build.sh ...   # dev settings (.mise/config.dev.toml)
#
#   (default)      every *_observer_mqtt environment, published
#                  to FIRMWARE_PUBLISH_DIR
#   --variant ENV  build only ENV (repeatable) for local testing. Never
#                  published to FIRMWARE_PUBLISH_DIR: it goes to .pio/meshtender
#                  and out/, so a test build can't reach devices over OTA.
#   --beta         use the beta channel (OTA_MANIFEST_BASE_DEV_URL)
#   --force        rebuild environments that are already published
#
# A release skips any environment already published for this base version from
# a commit whose firmware matches HEAD (only MeshTender's build scripts and
# docs may differ), so a run that failed partway, or one that follows
# publishing a few boards by hand, builds only what's missing. Uncommitted
# firmware changes turn skipping off. --variant builds never skip.
#
# Each environment builds on its own; one that fails is skipped and the rest
# are still published. Logs go to .pio/logs/<ENV>.log. The script exits
# non-zero if any failed. PlatformIO uses every core, so on a machine in use
# run a release at low priority: nice -n 15 mise run build
#
# Settings (server key, OTA URLs, version tag) come from the mise
# environment in .mise/config.toml; run this with mise active or via `mise exec`.
#
# Output: <publish root>/<channel path>/ holds, per environment, the app image
# (.bin, used by `ota update`), the full image (-merged.bin, for cable flashing)
# and <ENV>.json, the manifest the device fetches. <publish root>/index.json
# lists every build there, for MeshTender's flashing UI. The publish root is
# the firmware host's document root.
#
# Overrides:
#   FIRMWARE_PUBLISH_DIR   release publish root (default: .pio/meshtender);
#                          must exist
#   FIRMWARE_VERSION       upstream base version (default: read from
#                          .github/workflows/build-observer-firmwares.yml)
#   FIRMWARE_BUILD_NUMBER  our build counter (default: the commit count of
#                          HEAD, raised above the newest build already
#                          published for this base version, so rewriting
#                          history can't make a release look older)
set -euo pipefail
cd "$(dirname "$0")/.."

# Prints the header comment above, however long it grows.
usage() { sed -n '2,/^[^#]/p' "$0" | sed '$d; s/^# \{0,1\}//'; }

beta=0
force=0
variants=()
while [ $# -gt 0 ]; do
  case "$1" in
    --beta) beta=1 ;;
    --force) force=1 ;;
    --variant)
      [ $# -ge 2 ] || { echo "--variant needs an environment name" >&2; exit 2; }
      variants+=("$2"); shift ;;
    --variant=*) variants+=("${1#--variant=}") ;;
    -h|--help) usage; exit 0 ;;
    *) echo "unknown argument: $1 (see --help)" >&2; exit 2 ;;
  esac
  shift
done

# Same discovery as upstream's build-observer-firmwares.yml.
all_envs=()
while IFS= read -r env; do all_envs+=("$env"); done < <(
  grep -rhoE '^\[env:[^]]*observer_mqtt\]' platformio.ini variants/*/platformio.ini \
    | sed -E 's/^\[env:(.*)\]$/\1/' | sort -u)

if [ ${#variants[@]} -gt 0 ]; then
  for v in "${variants[@]}"; do
    if ! printf '%s\n' "${all_envs[@]}" | grep -qxF "$v"; then
      echo "unknown variant: $v" >&2
      printf '%s\n' "${all_envs[@]}" | grep -iF "$v" | sed 's/^/  did you mean: /' >&2 || true
      exit 2
    fi
  done
  envs=("${variants[@]}")
else
  envs=("${all_envs[@]}")
fi

for var in MESHTENDER_SERVER_PUBKEY OBSERVER_VARIANT_TAG \
           OTA_MANIFEST_BASE_STABLE_URL OTA_MANIFEST_BASE_DEV_URL; do
  if [ -z "${!var:-}" ]; then
    echo "$var is not set: run inside the mise environment (mise exec -- $0)" >&2
    exit 1
  fi
done

if [ -z "${FIRMWARE_VERSION:-}" ]; then
  FIRMWARE_VERSION=$(sed -nE 's/^[[:space:]]*FIRMWARE_VERSION:[[:space:]]*(v[0-9]+\.[0-9]+\.[0-9]+).*/\1/p' \
    .github/workflows/build-observer-firmwares.yml | head -n 1)
fi
if [ -z "$FIRMWARE_VERSION" ]; then
  echo "could not determine FIRMWARE_VERSION; set it in the environment" >&2
  exit 1
fi

# Check the publish root before the slow build. A set path is never created: if
# it's a network share that isn't mounted, creating it would quietly publish to
# the local disk instead. The local root is under .pio because build.sh empties
# out/ on every run.
if [ ${#variants[@]} -gt 0 ]; then
  publish_root=.pio/meshtender
  mkdir -p "$publish_root"
elif [ -n "${FIRMWARE_PUBLISH_DIR:-}" ]; then
  publish_root=$FIRMWARE_PUBLISH_DIR
  if [ ! -d "$publish_root" ]; then
    echo "FIRMWARE_PUBLISH_DIR $publish_root not found (is it mounted?)" >&2
    exit 1
  fi
else
  publish_root=.pio/meshtender
  mkdir -p "$publish_root"
fi
if [ "$beta" = 1 ]; then
  OTA_MANIFEST_BASE_URL=$OTA_MANIFEST_BASE_DEV_URL
else
  OTA_MANIFEST_BASE_URL=$OTA_MANIFEST_BASE_STABLE_URL
fi
# The channel's path on the host, e.g. "v" or "beta/v".
channel_path=${OTA_MANIFEST_BASE_URL#*://*/}

commit_hash=$(git rev-parse --short HEAD)

# Files that don't go into the firmware: changing them doesn't make a published
# build stale.
not_firmware=(':(exclude)scripts/meshtender_*' ':(exclude)MESHTENDER.md')

# Every build published for this base version, one "<build> <hash> <env>" line.
published_list=$(python3 - "$publish_root/$channel_path" "$FIRMWARE_VERSION" <<'PY'
import json, sys
from pathlib import Path
for m in sorted(Path(sys.argv[1]).glob("*.json")):
    try:
        d = json.loads(m.read_text())
    except (OSError, ValueError):
        continue
    if d.get("baseVersion") == sys.argv[2] and isinstance(d.get("build"), int):
        print(d["build"], d.get("hash") or "-", m.stem)
PY
)

# Builds whose commit has the same firmware sources as HEAD are current.
# Uncommitted firmware changes make nothing current.
current_list=""
if git diff --quiet HEAD -- . "${not_firmware[@]}"; then
  for h in $(awk '{print $2}' <<<"$published_list" | sort -u); do
    if git cat-file -e "$h^{commit}" 2>/dev/null &&
       git diff --quiet "$h" HEAD -- . "${not_firmware[@]}"; then
      current_list+=$(awk -v h="$h" '$2 == h' <<<"$published_list")$'\n'
    fi
  done
else
  echo "uncommitted firmware changes: nothing published counts as current"
fi

# Devices compare build numbers within a base version and ignore a lower one,
# so a release must outnumber everything already published there. The commit
# count can go down (squashing or dropping our commits), so raise it if needed.
# When some boards are already current, the rest reuse their build number so
# the whole release shares one.
if [ -z "${FIRMWARE_BUILD_NUMBER:-}" ]; then
  FIRMWARE_BUILD_NUMBER=$(git rev-list --count HEAD)
  published=$(awk 'BEGIN {m = 0} $1 > m {m = $1} END {print m}' <<<"$published_list")
  current=$(awk 'BEGIN {m = 0} $1 > m {m = $1} END {print m}' <<<"$current_list")
  if [ "$current" -gt 0 ] && [ "$current" -ge "$published" ]; then
    FIRMWARE_BUILD_NUMBER=$current
  elif [ "$FIRMWARE_BUILD_NUMBER" -le "$published" ]; then
    echo "commit count $FIRMWARE_BUILD_NUMBER <= published build $published; using $((published + 1))"
    FIRMWARE_BUILD_NUMBER=$((published + 1))
  fi
fi

# Skip environments that are already current at this build number (see header).
if [ ${#variants[@]} -eq 0 ] && [ "$force" = 0 ]; then
  done_envs=$(awk -v b="$FIRMWARE_BUILD_NUMBER" '$1 == b {print $3}' <<<"$current_list")
  todo=()
  for env in "${envs[@]}"; do
    grep -qxF "$env" <<<"$done_envs" || todo+=("$env")
  done
  if [ ${#todo[@]} -lt ${#envs[@]} ]; then
    echo "skipping $(( ${#envs[@]} - ${#todo[@]} )) environment(s) already published at build $FIRMWARE_BUILD_NUMBER"
  fi
  envs=("${todo[@]+"${todo[@]}"}")
fi

export FIRMWARE_VERSION FIRMWARE_BUILD_NUMBER OTA_MANIFEST_BASE_URL
echo "Building ${#envs[@]} environment(s)"
echo "  version ${FIRMWARE_VERSION}.${FIRMWARE_BUILD_NUMBER}${OBSERVER_VARIANT_TAG}"
echo "  server key ${MESHTENDER_SERVER_PUBKEY:0:8}..."
echo "  OTA base $OTA_MANIFEST_BASE_URL"
echo "  publish to $publish_root"

# build.sh stops at the first failure and empties out/ every time it runs, so
# call it once per environment and publish each build before the next starts.
# Logs live outside out/ for the same reason.
mkdir -p .pio/logs
built=()
failed=()
start=$(date +%s)
for i in "${!envs[@]}"; do
  env=${envs[$i]}
  t=$(date +%s)
  log=.pio/logs/$env.log
  printf '[%d/%d] %s ... ' "$((i + 1))" "${#envs[@]}" "$env"
  if bash build.sh build-firmware "$env" > "$log" 2>&1 &&
     python3 scripts/meshtender_manifests.py \
       --out-dir out \
       --publish-dir "$publish_root/$channel_path" \
       --base-url "$OTA_MANIFEST_BASE_URL" \
       --version "$FIRMWARE_VERSION" \
       --build "$FIRMWARE_BUILD_NUMBER" \
       --hash "$commit_hash" \
       "$env" >> "$log" 2>&1; then
    built+=("$env")
    echo "ok ($(( $(date +%s) - t ))s)"
  else
    failed+=("$env")
    echo "FAILED, see $log"
  fi
done
echo "Built and published ${#built[@]}/${#envs[@]} in $(( ($(date +%s) - start) / 60 ))m"

# Rebuild the UI's index from everything under the publish root, including
# builds published earlier. The host URL is the OTA URL minus its path.
python3 scripts/meshtender_index.py --root "$publish_root" \
  --base-url "${OTA_MANIFEST_BASE_URL%"/$channel_path"}"

if [ ${#failed[@]} -gt 0 ]; then
  echo "Failed (not published): ${failed[*]}" >&2
  exit 1
fi
