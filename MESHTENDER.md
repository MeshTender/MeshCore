# MeshTender observer firmware

This branch (`meshtender`) is agessaman's observer firmware
(`agessaman/MeshCore`, branch `observer-firmware`) plus MeshTender's TX relay. It
isn't meant for upstream. To keep it cheap to sync, our code lives in our own
files, and upstream files only get a few hook lines.

## What it adds

- **TX relay on any MQTT slot.** When the owner turns it on for a slot, the
  observer subscribes to `meshtender/v1/<KEY>/tx` on that slot's broker.
  MeshTender publishes signed TX frames there (protocol v1). The observer checks
  each one (version, clock skew, signer is an ACL admin, Ed25519 signature bound
  to this observer's key, replay) and transmits the packet unchanged. It reports
  the outcome as JSON on `meshtender/v1/<KEY>/txresult` on the same slot.
  Replies come back through that broker's normal
  `meshcore/<IATA>/<KEY>/packets` uplink. TX is **off on every slot** until the
  owner turns it on.
- **Admin key on first boot.** MeshTender's server key (`MESHTENDER_SERVER_PUBKEY`)
  is added to the ACL as an admin. `/meshtender.json` records which key was
  added, so a key the owner removes isn't added back, while a build with a
  different key (dev vs production) adds that key once.
- **CLI.** `set mqttN.meshtender on|off`, `get mqttN.meshtender`, and
  `meshtender` (status: TX slots and whether each is subscribed, admin key, relay
  counters). These work over serial and through remote admin.
- **Version and OTA.** Builds report `vX.Y.Z.BUILD-meshtender-<hash>`, which is
  how MeshTender recognizes a relay-capable observer. `ota update` and `ota
  branch` fetch from our firmware host, never from upstream's host.

## Turning it on (owner instructions)

1. Flash the MeshTender build. MeshTender's server key is added as an admin on
   first boot.
2. Make sure the observer has Wi-Fi and IATA set, and is connected to a broker
   that MeshTender also uses. That broker must let the observer subscribe to
   `meshtender/v1/<KEY>/tx` and publish to `meshtender/v1/<KEY>/txresult`, and
   let MeshTender publish to the `tx` topic. Hosted brokers with strict topic
   ACLs may refuse this, so this usually means a broker you run.
3. Turn on TX for that slot, for example slot 2:
   ```
   set mqtt2.meshtender on
   ```
   It takes effect right away; no reboot is needed. Check with `meshtender`:
   `mqtt2:sub` means the subscribe request was sent. A broker that refuses the
   subscription won't be shown here, so if MeshTender gets no `txresult`, check
   the broker's ACL.

To turn it off, run `set mqtt2.meshtender off`. To stop MeshTender's admin
access altogether, remove its key from the ACL with `setperm <key> 0`. That
removal is permanent: it isn't re-added on the next boot.

## Our files

| File | Purpose |
|---|---|
| `src/helpers/MeshTenderTx.h` | Frame parser, check pipeline, result JSON (pure) |
| `src/helpers/MeshTenderConfig.h` | `/meshtender.json` and the CLI syntax (pure) |
| `src/helpers/MeshTenderRelay.{h,cpp}` | Device side: MQTT receive, mesh transmit, admin key, CLI |
| `test/test_meshtender_tx/`, `test/test_meshtender_config/` | Host tests |
| `scripts/meshtender_build.sh`, `scripts/meshtender_manifests.py` | Local builds and OTA manifests |
| `.mise/config.toml` | Tool versions and every MeshTender build setting (see below) |
| `.mise/config.dev.toml` | Your local dev overrides, loaded with `MISE_ENV=dev` (not committed) |

## Upstream files we touch

Keep this list short. Re-check it after every sync.

| File | Change |
|---|---|
| `build.sh` | `OBSERVER_VARIANT_TAG` can replace the `-observer` version tag |
| `lib/PsychicMqttClient/src/PsychicMqttClient.h` | `getMqttClient()` accessor, so we can read binary payloads with their length |
| `src/helpers/bridges/MQTTBridge.cpp` | Include, `onSlotConnected()` after a slot connects, `serviceSlot()` each loop |
| `examples/simple_room_server/MyMesh.cpp` | Include, `begin()` after the ACL loads, `loop()`, `handleCommand()` |
| `examples/simple_repeater/MyMesh.cpp` | Same as the room server |

## Build settings

`.mise/config.toml` holds every MeshTender-specific setting as an environment
variable: the server key, the OTA URLs and the version tag.
`PLATFORMIO_BUILD_FLAGS` passes the key into every PlatformIO build. Nothing
MeshTender-specific is hard-coded in the firmware, and an observer build
outside the mise environment fails with a clear `#error`.

To build for MeshTender's dev server, create `.mise/config.dev.toml` (git
ignores it) and run with `MISE_ENV=dev`:

```toml
[env]
MESHTENDER_SERVER_PUBKEY = "3d8397163091e2e3a287f3023b264f9506d1ea5f51281f01bcc97232e4f00130"
```

PlatformIO resolves `${sysenv.*}` at build time, so overriding the key is
enough. If you override an OTA URL, override all three.

## Build and publish

```sh
mise install                                   # PlatformIO, Python, uv
nice -n 15 mise run build                      # release: all boards, production channel
mise run build -- --variant heltec_v4_room_server_observer_mqtt   # one board, local only
MISE_ENV=dev scripts/meshtender_build.sh --beta --variant Heltec_v3_room_server_observer_mqtt
```

- The base version comes from upstream's `build-observer-firmwares.yml`. The
  build number defaults to `git rev-list --count HEAD`, raised above the newest
  build already published for that base version. Devices ignore a lower build
  number, so squashing our commits can't strand them on an older release.
- A release (no `--variant`) builds every `*_observer_mqtt` board and
  publishes each one as it finishes to `$FIRMWARE_PUBLISH_DIR/v/` (or
  `beta/v/`): the app image, the merged image for cable flashing, and
  `<env>.json`. Point `FIRMWARE_PUBLISH_DIR` at the firmware host's document
  root; the script stops if it doesn't exist (for example, an unmounted
  share). Unset, it publishes to `.pio/meshtender/`. A board that fails is
  skipped and listed at the end; logs are in `.pio/logs/`. It takes about
  40 minutes on an 18-core Mac.
- A release skips boards already published for this base version from a
  commit with the same firmware sources (changes to our build scripts and this
  file don't count), and reuses their build number for the rest. Rerunning
  after a partial failure, or after publishing a few boards by hand, builds
  only what's missing. Uncommitted firmware changes turn this off, and
  `--force` rebuilds everything.
- `--variant` builds are for local testing and never go to
  `FIRMWARE_PUBLISH_DIR`, so a test build can't reach devices over OTA. The
  images are in `out/` and `.pio/meshtender/`.
- `index.json` at the publish root lists every build still there, for
  MeshTender's flashing UI (see `scripts/meshtender_index.py`).
- To flash a board by cable, build with the script and then upload that build
  without rebuilding:
  `scripts/meshtender_build.sh <env> && pio run -e <env> -t nobuild -t upload`.
  A plain `pio run -t upload` has the MeshTender key, but not the
  `-meshtender-` version tag (so MeshTender won't recognize the observer) or
  OTA, because only `build.sh` sets those.

**Firmware host requirements.** `ota check` fetches `<base>/<env>.json` over
**plain HTTP**, so don't redirect `*.json` to HTTPS. `ota update` fetches the
manifest and the `.bin` over **HTTPS** and checks the certificate against the
firmware's built-in CA bundle, so it needs a publicly trusted certificate (for
example, Let's Encrypt).

## Host tests

```sh
pio test -e native                             # everything
pio test -e native -f test_meshtender_tx -f test_meshtender_config
```

## Syncing with upstream (monthly)

```sh
git fetch agessaman
git rebase agessaman/observer-firmware         # our commits are small and self-contained
pio test -e native
scripts/meshtender_build.sh                    # one build per example (room server, repeater)
git push --force-with-lease meshtender meshtender
```

If a hook no longer applies, re-check the hook's context in the files listed
above. Also check `MQTT_OWNERSHIP.md` if the bridge's threading model changed.
