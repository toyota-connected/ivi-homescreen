#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Toyota Connected North America

#
# multi_view_single_engine.sh — validate that ONE Flutter engine drives TWO
# outputs.
#
# One bundle is launched with a config listing two outputs; the harness
# asserts the single engine brought up BOTH connectors and that BOTH CRTCs are
# presenting (page flips), then optionally captures a PNG per output.
#
# Rigs:
#   - Real hardware:  DRM_DEVICE=/dev/dri/card1 CONNECTOR_A=HDMI-A-1 CONNECTOR_B=DP-1
#   - Portable/CI:    provision two virtual outputs first, then point at the vkms card:
#                       sudo third_party/drm-cxx/scripts/vkms_dual.sh up
#                       DRM_DEVICE=/dev/dri/cardN CONNECTOR_A=... CONNECTOR_B=... SOFTWARE_RENDER=1 ...
#
# Env:
#   HOMESCREEN       path to the homescreen binary (required)
#   BUNDLE           path to the multi_view_test bundle (required)
#   DRM_DEVICE       /dev/dri/cardN. Unset = auto-detect the vkms card.
#                    Card numbering is NOT stable, and this harness takes DRM
#                    master and drives a modeset, so there is deliberately no
#                    numeric default -- one would blank a real display on any
#                    machine where that number is the GPU. Set it explicitly to
#                    opt in to real hardware.
#   CONNECTOR_A      first output connector    (default: 1st on the card)
#   CONNECTOR_B      second output connector   (default: 2nd on the card)
#   DURATION         seconds to run            (default 6)
#   STARTUP_GRACE    seconds before liveness   (default 2)
#   COUNT_FLIPS      1 = prove page flips on both CRTCs via strace (default 0)
#   CAPTURE          1 = dump a PNG per output via IVI_DRM_CAPTURE + SIGUSR1 (default 0)
#   SOFTWARE_RENDER  1 = LIBGL_ALWAYS_SOFTWARE=1 (vkms/llvmpipe)
#   MULTI_VIEW_PV_PRODUCER
#                    a built pv_bench producer (test/integration/pv_bench); the
#                    app then shows its platform view in view 1, and the
#                    harness asserts its frames are reported presented (#965)
#                    and that view 1's display reports a clock of its own
#                    (ihs_pv_flutter_view_frame_clock, #966)
#   KEEP_LOG         1 = keep the shell log and the strace capture on exit and
#                    say where (default 0). Every assertion reads one of them --
#                    the per-connector startup lines, the engine-index count, the
#                    error scan, the page-flip count -- and a failure dumps only
#                    the last 40 lines before the trap removed the rest. The
#                    bundle copy is still deleted either way; it is rebuilt every
#                    run and is the only bulky thing here.
#   --check          verify prerequisites only, do not launch
set -uo pipefail

HOMESCREEN="${HOMESCREEN:-}"
BUNDLE="${BUNDLE:-}"
# No numeric defaults: see the DRM_DEVICE note above.
DRM_DEVICE="${DRM_DEVICE:-}"
CONNECTOR_A="${CONNECTOR_A:-}"
CONNECTOR_B="${CONNECTOR_B:-}"
DURATION="${DURATION:-6}"
STARTUP_GRACE="${STARTUP_GRACE:-2}"
COUNT_FLIPS="${COUNT_FLIPS:-0}"
CAPTURE="${CAPTURE:-0}"
SOFTWARE_RENDER="${SOFTWARE_RENDER:-0}"
# Read inside the EXIT trap, so it needs a default here rather than at the use
# site: under `set -u` an unset variable there aborts the trap itself.
KEEP_LOG="${KEEP_LOG:-0}"

die() { echo "FAIL: $*" >&2; exit 1; }
note() { echo "  $*"; }

[ -n "$HOMESCREEN" ] || die "set HOMESCREEN to the homescreen binary"
[ -x "$HOMESCREEN" ] || die "HOMESCREEN not executable: $HOMESCREEN"
[ -n "$BUNDLE" ] || die "set BUNDLE to the multi_view_test bundle dir"
[ -d "$BUNDLE" ] || die "BUNDLE not a directory: $BUNDLE"
# Shared DRM discovery: see test/lib/drm_card.sh for why nothing is hardcoded.
# shellcheck source=test/lib/drm_card.sh
source "$(dirname "${BASH_SOURCE[0]}")/lib/drm_card.sh"

# Auto-detection resolves vkms and nothing else, so it can never pick a real
# GPU by accident; naming a node explicitly is how you ask for one.
if [ -z "$DRM_DEVICE" ]; then
  DRM_DEVICE="$(ihs_find_vkms_card 2)" \
    || die "no vkms card found; set DRM_DEVICE explicitly to target real hardware"
fi
[ -c "$DRM_DEVICE" ] || die "DRM_DEVICE not a device node: $DRM_DEVICE"

# Connector names are card-specific (Virtual-N on vkms, HDMI-A-1/DP-1 on a real
# GPU), so read them off the resolved card rather than defaulting to either set.
if [ -z "$CONNECTOR_A" ]; then
  mapfile -t _CONNS < <(ihs_connectors_of "$(basename "$DRM_DEVICE")")
  CONNECTOR_A="${_CONNS[0]:-}"
  CONNECTOR_B="${_CONNS[1]:-}"
fi
[ -n "$CONNECTOR_A" ] && [ -n "$CONNECTOR_B" ] \
  || die "need 2 scanout connectors on $(basename "$DRM_DEVICE")"

# The binary must be DRM-KMS-EGL built (the compositor scans out to KMS).
if [ "$(strings "$HOMESCREEN" | grep -c '\[DrmBackend\]')" -eq 0 ]; then
  die "binary has no [DrmBackend] strings — build with BUILD_BACKEND_DRM_KMS_EGL=ON"
fi

if [ "${1:-}" = "--check" ]; then
  echo "OK: prerequisites present ($HOMESCREEN, $BUNDLE, $DRM_DEVICE)"
  exit 0
fi

# Work on a throwaway copy so we can drop in a config without touching
# the source bundle.
WORK="$(mktemp -d)"

# One EXIT trap for the whole script. A second one used to be installed after
# LOG existed, and bash keeps only the last -- so a half-applied change to
# either silently wins, which bash -n cannot see.
#
# KEEP_LOG=1 keeps the shell log and the strace capture. Every assertion below
# reads one of them, and a failure dumps only the last 40 lines. WORK is removed
# either way: it is a full `cp -rL` of the bundle, rebuilt every run, and the
# only bulky thing here.
#
# LOG and FLIP_LOG are referenced with ${VAR:-} because the trap is armed before
# either exists; under `set -u` an unset one would abort the trap itself.
cleanup() {
    if [ "$KEEP_LOG" = "1" ]; then
        [ -n "${LOG:-}" ] && note "shell log kept: $LOG"
        [ -n "${FLIP_LOG:-}" ] && [ -s "${FLIP_LOG:-}" ] && note "strace capture kept: $FLIP_LOG"
        rm -rf "$WORK"
    else
        rm -rf "$WORK" "${LOG:-}" "${FLIP_LOG:-}"
    fi
    return 0
}
trap cleanup EXIT
cp -rL "$BUNDLE"/. "$WORK/"

# Config: ONE [[view]] (one engine) listing TWO outputs.
cat > "$WORK/config.toml" <<EOF
[global]
app_id = "multi_view_test"

[[view]]

  [view.backend]
  type = "drm-kms-egl"

    [view.backend.drm]
    device = "$DRM_DEVICE"

  [[view.output]]
  drm_connector = "$CONNECTOR_A"
  x = 0

  [[view.output]]
  drm_connector = "$CONNECTOR_B"
  x = 3840
EOF

LOG="$(mktemp)"

ENV=()
[ "$SOFTWARE_RENDER" = "1" ] && ENV+=("LIBGL_ALWAYS_SOFTWARE=1")
[ -n "${MULTI_VIEW_PV_PRODUCER:-}" ] && ENV+=("PV_BENCH_VIEW_CLOCK=1")
[ "$CAPTURE" = "1" ] && ENV+=("IVI_DRM_CAPTURE=1")

echo "launching one engine -> $CONNECTOR_A + $CONNECTOR_B on $DRM_DEVICE"
env "${ENV[@]}" "$HOMESCREEN" -b "$WORK" --drm-device "$DRM_DEVICE" -d >"$LOG" 2>&1 &
HS_PID=$!

sleep "$STARTUP_GRACE"
kill -0 "$HS_PID" 2>/dev/null || { sed -n '1,40p' "$LOG"; die "homescreen exited during startup"; }

FLIP_LOG=""
if [ "$COUNT_FLIPS" = "1" ]; then
  FLIP_LOG="$(mktemp)"
  timeout 3 strace -f -p "$HS_PID" -e trace=ioctl 2>"$FLIP_LOG" || true
fi

[ "$CAPTURE" = "1" ] && kill -USR1 "$HS_PID" 2>/dev/null

sleep "$DURATION"
kill -TERM "$HS_PID" 2>/dev/null
wait "$HS_PID" 2>/dev/null

# --- assertions ---------------------------------------------------------------
fail=0

# 1. The single engine must have brought up BOTH connectors.
#
# The two outputs announce themselves differently, and only the primary matched
# the patterns this used to look for:
#
#   primary      [DrmBackend] picked connector DSI-1 via user pin (--drm-connector)
#                [OutputManager] view bound to output 'DSI-1'
#   additional   [DrmBackend] additional output 'HDMI-A-1': connector=35 crtc=104 ...
#
# The additional form puts the connector name before "connector=", so
# "connector=.*$c" cannot match it, and it never gets a "bound to output" line.
# The check therefore failed for the second output -- the one this harness
# exists to verify -- however well it came up.
for c in "$CONNECTOR_A" "$CONNECTOR_B"; do
  if grep -aq "\[DrmBackend\] .*connector.*$c" "$LOG" \
     || grep -aq "connector=.*$c" "$LOG" \
     || grep -aq "bound to output '$c'" "$LOG" \
     || grep -aq "additional output '$c'" "$LOG"; then
    note "output up: $c"
  else
    echo "FAIL: no startup line for connector $c" >&2; fail=1
  fi
done

# 2. Exactly one engine drives both outputs.
#
# This used to look for "(1) Engine running", which is IHS_DEBUG -- and
# IHS_DEBUG compiles to ((void)0) under NDEBUG. In a release build the string
# does not exist, the grep never matches, and the check reports "single engine"
# no matter how many engines started. It could only ever fail in a Debug build,
# which is not the binary that ships.
#
# Count distinct engine indices instead, from markers that survive release.
# Engine::Engine logs exactly one of these at info level per engine: "Loading
# AOT" for an AOT bundle, "Runtime=debug" for a JIT one.
engine_indices=$(grep -aoE "\([0-9]+\) (Loading AOT|Runtime=debug)" "$LOG" \
                 | grep -oE "^\(?[0-9]+" | tr -d '(' | sort -un)
engine_count=$(printf '%s' "$engine_indices" | grep -c . || true)

if [ "$engine_count" -eq 0 ]; then
  # Neither marker appeared, so no engine got as far as choosing a runtime.
  # Reporting "single engine" here is what the old check did, and it is the
  # failure mode worth avoiding: absence of evidence read as evidence.
  echo "FAIL: no engine start markers in the log; the run proves nothing" >&2
  fail=1
elif [ "$engine_count" -gt 1 ]; then
  echo "FAIL: $engine_count engines started (indices: $(echo $engine_indices | tr '\n' ' ')); expected exactly one" >&2
  fail=1
else
  note "single engine (one index, both outputs)"
fi

# 3. No fatal/error spdlog lines.
#
# The shell logs "04:01:53.161 [E] SHEL: ..." -- timestamp, level, context. A
# pattern needing "] [E] " wants a bracket immediately before the level, which
# this format never supplies, so it reported a clean log on runs carrying
# errors. Anchored to the timestamp so a message that quotes a level in its own
# text cannot forge a failure.
if grep -aqE '^[0-9][0-9:.]* \[[CE]\] ' "$LOG"; then
  echo "FAIL: error/critical log lines:" >&2
  grep -aE '^[0-9][0-9:.]* \[[CE]\] ' "$LOG" | head >&2
  fail=1
fi

# 4. Optional: page flips on BOTH CRTCs.
if [ "$COUNT_FLIPS" = "1" ]; then
  # grep -c prints 0 itself when nothing matches, then exits 1: "|| echo 0"
  # would add a second 0 and break the comparison below.
  flips=$(grep -c "DRM_IOCTL_MODE_PAGE_FLIP\|DRM_IOCTL_MODE_ATOMIC" "$FLIP_LOG" 2>/dev/null || true)
  flips=${flips:-0}
  if [ "$flips" -ge 2 ]; then
    note "page-flip/atomic ioctls observed: $flips"
  else
    echo "FAIL: expected flips on both CRTCs, saw $flips" >&2; fail=1
  fi
  # No rm here: cleanup() owns it. Removing the capture at this point would
  # destroy the evidence for the assertion immediately above -- including with
  # KEEP_LOG=1, since this runs long before the trap does.
fi

# 5. Every view on a display of its own (#962).
#
# The app prints "multi_view_test view <id> display <id> ..." for each view at
# start and on every metrics change; the last line per view is the one that
# counts. A view whose display was never published prints "THREW" instead,
# which is what dart:ui does to an app that asks for it.
reports=$(grep -aoE "multi_view_test view [0-9]+ .*" "$LOG" \
          | awk '{ last[$3] = $0 } END { for (v in last) print last[v] }' || true)
views=$(printf '%s\n' "$reports" | grep -c "view" || true)
displays=$(printf '%s\n' "$reports" | grep -oE " display [0-9]+ " | sort -u | grep -c . || true)
if printf '%s\n' "$reports" | grep -q "THREW"; then
  echo "FAIL: a view could not find its display:" >&2
  printf '%s\n' "$reports" | grep "THREW" >&2
  fail=1
elif [ "${views:-0}" -lt 2 ]; then
  echo "FAIL: the app reported ${views:-0} view(s); expected 2" >&2; fail=1
elif [ "${displays:-0}" -ne "$views" ]; then
  echo "FAIL: $views views on $displays display(s); each needs its own:" >&2
  printf '%s\n' "$reports" >&2
  fail=1
else
  note "each view on its own display:"
  printf '%s\n' "$reports" | sort | sed 's/^/    /'
fi

# 6. With a producer: the platform view in view 1 is reported presented, and
# view 1's display reports its own clock, at a plausible period (the producer
# logs both once a second).
if [ -n "${MULTI_VIEW_PV_PRODUCER:-}" ]; then
  rate=$(grep -aoE "[0-9.]+ presented/s" "$LOG" | cut -d' ' -f1 \
         | sort -n | tail -1)
  if ! grep -aq "multi_view_test platform view in view 1" "$LOG"; then
    echo "FAIL: the app put no platform view in view 1 (producer not loaded?)" >&2
    fail=1
  elif awk -v r="${rate:-0}" 'BEGIN { exit !(r >= 10) }'; then
    note "platform view in view 1: ${rate} presented/s"
  else
    echo "FAIL: the platform view in view 1 reported ${rate:-no} presented/s" >&2
    fail=1
  fi
  clock=$(grep -aoE "view 1 clock: .*" "$LOG" | tail -1 || true)
  period=$(printf '%s\n' "$clock" | grep -oE "period [0-9.]+" | cut -d' ' -f2)
  if [ -n "$period" ] && awk -v p="$period" 'BEGIN { exit !(p >= 5 && p <= 50) }'; then
    note "$clock"
  else
    echo "FAIL: view 1's display reported no clock: ${clock:-nothing logged}" >&2
    fail=1
  fi
fi

if [ "$CAPTURE" = "1" ]; then
  grep -aoE "\[DrmCapture\] wrote .*" "$LOG" | sed 's/^/  /' || true
fi

if [ "$fail" -ne 0 ]; then
  echo "--- last 40 log lines ---" >&2
  tail -40 "$LOG" >&2
  die "multi-view single-engine assertions failed"
fi

echo "PASS: one engine drove $CONNECTOR_A + $CONNECTOR_B"
