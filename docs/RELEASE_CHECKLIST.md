# Release Checklist

Use this checklist to keep the repository up to date with minimal overhead.

## Before Build

1. Bump `FW_VERSION` in the `platformio.ini` build flags, the version badge at the top of `README.md`, and add the matching top entry in `CHANGELOG.md`. The three must agree (`tools/prepush.sh` checks this). Never reuse a version string for different source code.
2. Read [OTA Operations Guide](OTA_OPERATIONS.md) if the release may be deployed over the network.
3. Confirm `include/secrets.h` and `include/known_devices.h` are still untracked.
4. Decide whether the change is:
   - internal-only
   - user-visible
   - release-worthy

## After Code Changes

1. Add or update the release entry in `CHANGELOG.md`.
2. If the change is user-visible, update the relevant `README.md` sections:
   - latest release callout
   - features
   - API endpoints
   - known issues
   - roadmap
3. If the web UI changed, replace the affected files in `docs/screenshots/` with anonymized captures.

## Build And Verify

0. Run the local CI mirror before anything else (`--fast` runs only native tests and the version check):

```bash
tools/prepush.sh
```

1. Run native unit tests and static analysis:

```bash
pio test -e native
bash tools/run_cppcheck.sh
```

2. Build the CSI firmware:

```bash
pio run -e esp32_poe_csi
```

3. If needed, also build the radar-only variant:

```bash
pio run -e esp32_poe
```

4. Verify the version string in the firmware output and serial boot log.

## Soak Before Release

Do not tag a release on unit tests alone. Run the candidate build on real hardware first:

- at least 7 days of continuous running
- at least 2 nodes (ideally different boards or network conditions)
- bounded sampling of `/api/health` (see `tools/soak/verify_release.py`)

Watch for:

1. No `publish stale` messages in the device log.
2. `reconnect_total` stays flat (no reconnect loop).
3. `reset_history` shows no unexpected resets or panics.
4. Free heap and largest free block show no downward trend.

Any failure restarts the soak after the fix.

## Archive The ELF

For every firmware you build for deployment or release, keep `firmware.elf` together with the `.bin`, the commit SHA and the build environment name. Core dumps can only be decoded against the exact ELF that produced them.

## OTA Deployment Gate

Before flashing any device over the network:

1. Run a dry-run identity check with `tools/pull_ota_deploy.sh`.
2. Verify at least one hardware identity value, preferably MAC plus MQTT id or hostname.
3. Record current firmware, target identity, artifact size, and MD5.
4. Prefer Pull OTA with MD5. Use multipart `/api/update` only as an accepted-risk fallback.
5. After flashing, verify `/api/version`, `/api/health`, and `/api/ota/status` when supported.

## Local Artifact Handling

If you keep local firmware binaries in the project root for deployment, use a versioned filename:

```bash
firmware-vX.Y.Z-poe-wifi-csi.bin
```

Those binaries are local release artifacts, not part of the public documentation set.

## Before Push

1. Run `git diff --stat` and scan the changed files.
2. Anonymization check: no real filesystem paths, usernames, hostnames, public IPs or SSH endpoints, SSIDs, coordinates, tokens or passwords in code, docs, screenshots, commit messages or branch names (the anonymization step of `tools/prepush.sh` greps the diff against the base ref).
3. Commit code and doc updates together; squash WIP commits of one piece of work.
4. Re-run `tools/prepush.sh` on the final commit.

## Tag And Release

1. Push the branch and wait for CI to turn green.
2. Merge to `main`, then create the tag `vX.Y.Z` on the merged commit.
3. Create the GitHub release from the tag, using the CHANGELOG entry as notes and attaching the built binary.
4. Check CI again after the push.

## If The Device Is Not Reachable

Still publish the source and documentation updates if the release is real. Deployment confirmation can wait. Do not leave `README.md` and `CHANGELOG.md` stale just because remote OTA or domain access is unavailable.
