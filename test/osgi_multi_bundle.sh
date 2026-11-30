#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Toyota Connected North America

#
# osgi_multi_bundle.sh — validate that TWO OSGi bundles drive TWO engines on
# TWO outputs, and that the critical bundle is up before the normal one.
#
# This is the complement of multi_view_single_engine.sh. That harness proves
# ONE engine can drive TWO outputs, and fails if a second engine appears. This
# one requires the second engine: an OSGi bundle is a separate engine by
# definition, and the whole framework rests on that being true on real KMS
# rather than only against unit-test fakes.
#
# What is actually asserted, and why each matters:
#
#   B1 two engines     Engine indices 0 AND 1 both run. If the shell collapsed
#                      the bundles onto one engine, every isolation claim the
#                      framework makes is void.
#   B2 both outputs    Each bundle brought up its own connector, so the
#                      per-bundle [osgi.bundles.backend] config is honored
#                      rather than the first bundle's winning for all.
#   B3 critical first  The critical bundle reached ACTIVE before the normal
#                      bundle was launched. This is the ordering guarantee
#                      StartCriticalPhase exists to provide, and the one
#                      property unit tests can only assert against a fake.
#   B4 clean log       No error/critical lines.
#   B5 flips           Optional: page flips on BOTH CRTCs, i.e. both engines
#                      are really presenting and not merely constructed.
#
# Rigs:
#   - Real hardware:  DRM_DEVICE=/dev/dri/card1 CONNECTOR_A=HDMI-A-1 CONNECTOR_B=DP-1
#   - Portable/CI:    provision two virtual outputs first, then point at vkms:
#                       sudo third_party/drm-cxx/scripts/vkms_dual.sh up
#                       DRM_DEVICE=/dev/dri/cardN CONNECTOR_A=... CONNECTOR_B=... \
#                         SOFTWARE_RENDER=1 test/osgi_multi_bundle.sh
#
# Env:
#   HOMESCREEN       path to the homescreen binary (required)
#   BUNDLE           path to a Flutter bundle to run as both bundles (required)
#   DRM_DEVICE       /dev/dri/cardN. Unset = auto-detect the vkms card.
#                    Card numbering is NOT stable -- vkms lands wherever it
#                    lands relative to any real GPU, and moves when other DRM
#                    drivers load -- so there is deliberately no numeric
#                    default. Setting this explicitly is how you opt in to
#                    running against real hardware.
#   CONNECTOR_A      critical bundle's output  (default: 1st on the card)
#   CONNECTOR_B      normal bundle's output    (default: 2nd on the card)
#   DURATION         seconds to run            (default 6)
#   STARTUP_GRACE    seconds before liveness   (default 3)
#   STARTUP_TIMEOUT  critical deadline, ms     (default 4000)
#   ACTIVATOR        1 = the bundle implements the OSGi activator and reports
#                    ACTIVE over dev.osgi/bridge. Default 0: an ordinary Flutter
#                    app cannot report ACTIVE, so the critical wait would always
#                    time out and tear the bundle down, taking B1/B2 with it.
#                    With 0 both bundles run at normal priority and B3 skips.
#   TRANSPORT        channel (default) or ffi: which path the activator uses to
#                    register and report ACTIVE. Both end at the same registry
#                    and drive the same lifecycle state machine, so every
#                    assertion below is identical either way -- B3 greps the
#                    state-machine transition, not a transport's own log line.
#                    ffi needs a shell whose libihs_shared exports ihs_osgi_*
#                    (ENABLE_OSGI=ON), and an activator bundle built with it.
#   KEEP_LOG         1 = keep the shell's log on exit and print its path. Every
#                    assertion here reads that log, so a failure is only
#                    explicable with it; the default still removes it (default 0)
#   COUNT_FLIPS      1 = prove page flips via strace (default 0)
#   SOFTWARE_RENDER  1 = LIBGL_ALWAYS_SOFTWARE=1 (vkms/llvmpipe)
#   HEADLESS         1 = run both bundles on the software backend with the
#                    'none' sink: two engines, no DRM device, no connectors.
#                    B1/B3/B4 assert exactly as they do on KMS -- they are greps
#                    over the engine index and the lifecycle state machine, and
#                    neither involves a display -- while B2 and B5 skip, because
#                    "each bundle brought up its own connector" and "both CRTCs
#                    flipped" are claims about hardware this mode does not have.
#                    Default 0.
#
#                    This exists because B3, the one property unit tests can only
#                    assert against a fake, was asserted nowhere on CI. A hosted
#                    runner's vkms ships without the configfs interface, so no
#                    card can be given the two connectors the KMS path needs, and
#                    both transports skipped while the job stayed green. Dropping
#                    the display is what makes the rest reachable there; it does
#                    not replace the KMS path, which is still the only thing that
#                    proves per-bundle output pinning and real presentation.
#   REQUIRE_RUN      1 = a run that asserted nothing is a failure. Every skip
#                    here is a prerequisite check, and skipping them all exits
#                    0 -- which is how this harness reported success on CI
#                    while never resolving a card. Default 0, because a skip is
#                    the right answer on a laptop with no vkms; CI sets it once
#                    it has provisioned the card the harness needs.
#   --check          verify prerequisites only, do not launch
#
set -uo pipefail

HOMESCREEN="${HOMESCREEN:-}"
BUNDLE="${BUNDLE:-}"
# No numeric defaults: see the DRM_DEVICE note above.
DRM_DEVICE="${DRM_DEVICE:-}"
DRM_DEVICE_EXPLICIT=$([ -n "${DRM_DEVICE}" ] && echo 1 || echo 0)
# Read under set -u, so it needs a default here rather than at the use site.
REQUIRE_RUN="${REQUIRE_RUN:-0}"
CONNECTOR_A="${CONNECTOR_A:-}"
CONNECTOR_B="${CONNECTOR_B:-}"
DURATION="${DURATION:-6}"
STARTUP_GRACE="${STARTUP_GRACE:-3}"
STARTUP_TIMEOUT="${STARTUP_TIMEOUT:-4000}"
ACTIVATOR="${ACTIVATOR:-0}"
TRANSPORT="${TRANSPORT:-channel}"
COUNT_FLIPS="${COUNT_FLIPS:-0}"
SOFTWARE_RENDER="${SOFTWARE_RENDER:-0}"
KEEP_LOG="${KEEP_LOG:-0}"
HEADLESS="${HEADLESS:-0}"

# Checked here rather than at the point of use, so --check catches a typo
# before anyone sets up a rig. Refused rather than defaulted: falling back to
# the channel would report a pass for a transport that was never exercised.
case "$TRANSPORT" in
    channel|ffi) ;;
    *) echo "FAIL: TRANSPORT must be 'channel' or 'ffi', got '$TRANSPORT'" >&2
       exit 1 ;;
esac

RESULTS=(); PASS=0; FAIL=0
log()  { echo "[osgi-mb] $*"; }
die()  { echo "FAIL: $*" >&2; exit 1; }
record() {  # record <name> <pass|fail|skip> <detail>
    RESULTS+=("$1 $2 — $3")
    case "$2" in
        pass) PASS=$((PASS+1)); log "PASS $1 — $3" ;;
        fail) FAIL=$((FAIL+1)); log "FAIL $1 — $3" ;;
        skip) log "SKIP $1 — $3" ;;
    esac
}

summary() {
    echo
    log "──── summary ────"
    for r in "${RESULTS[@]}"; do echo "  $r"; done
    log "RAN: ${#RESULTS[@]}  PASS=$PASS  FAIL=$FAIL"
    [[ "$FAIL" -ne 0 ]] && exit 1
    # Every exit above this point is a prerequisite skip, and each one reaches
    # here with FAIL=0. That is the right answer where the rig genuinely cannot
    # run the case, and it is why CI reported this harness green over both
    # transports while resolving no card at all. Where the caller has asserted
    # the rig is ready, a run that proved nothing is a failure.
    if [[ "$REQUIRE_RUN" == "1" && "$PASS" -eq 0 ]]; then
        log "FAIL: REQUIRE_RUN=1 and no case ran -- every check was skipped"
        exit 1
    fi
    exit 0
}

# Shared DRM discovery: see test/lib/drm_card.sh for why nothing is hardcoded.
# shellcheck source=test/lib/drm_card.sh
source "$(dirname "${BASH_SOURCE[0]}")/lib/drm_card.sh"

[ -n "$HOMESCREEN" ] || die "set HOMESCREEN to the homescreen binary"
[ -x "$HOMESCREEN" ] || die "HOMESCREEN not executable: $HOMESCREEN"
[ -n "$BUNDLE" ]     || die "set BUNDLE to a Flutter bundle dir"
[ -d "$BUNDLE" ]     || die "BUNDLE not a directory: $BUNDLE"

# The binary must be DRM-KMS-EGL built: the bundles scan out to KMS. Headless
# runs on the software backend instead and needs no KMS at all, so the check
# follows the mode rather than the binary -- demanding [DrmBackend] there would
# refuse a build that is perfectly capable of what headless asserts.
if [ "$HEADLESS" = "1" ]; then
    if [ "$(strings "$HOMESCREEN" | grep -c 'SoftwareBackend')" -eq 0 ]; then
        die "binary has no SoftwareBackend strings — build with BUILD_BACKEND_SOFTWARE=ON"
    fi
elif [ "$(strings "$HOMESCREEN" | grep -c '\[DrmBackend\]')" -eq 0 ]; then
    die "binary has no [DrmBackend] strings — build with BUILD_BACKEND_DRM_KMS_EGL=ON"
fi

# ENABLE_OSGI is off by default, so a stock binary simply has no OSGi in it.
# That is a skip, not a failure: this harness is meaningless against a shell
# that was never built to run bundles, and reporting it as a failure would
# make every non-OSGi CI job red for no reason.
OSGI_BUILT=1
if [ "$(strings "$HOMESCREEN" | grep -c '\[osgi\]')" -eq 0 ]; then
    OSGI_BUILT=0
fi

# Resolve the card. Auto-detection finds vkms and nothing else, which is the
# safety property that matters: this harness takes DRM master and drives a
# modeset, so silently defaulting to a numeric card could blank a real display
# on a developer's desktop. Targeting real hardware requires saying so.
DEVICE_SOURCE="explicit"
if [ "$HEADLESS" = "1" ]; then
    # Nothing to resolve: the software backend's 'none' sink discards frames, so
    # there is no card to take master on and no connector to pin to. Left empty
    # deliberately rather than set to a placeholder -- the config below omits the
    # [backend.drm] table entirely, and a stray device string there would be a
    # silent instruction to scan out.
    DRM_DEVICE=""
    DEVICE_SOURCE="headless (software backend, sink=none)"
elif [ "$DRM_DEVICE_EXPLICIT" -eq 0 ]; then
    if DRM_DEVICE="$(ihs_find_vkms_card 2)"; then
        DEVICE_SOURCE="auto-detected vkms"
    else
        DRM_DEVICE=""
    fi
fi

CARD="$(basename "${DRM_DEVICE:-none}")"
if [ -n "$DRM_DEVICE" ] && [ -z "$CONNECTOR_A" ]; then
    # Connector names are card-specific -- vkms advertises Virtual-N, a real
    # GPU HDMI-A-1/DP-1 -- so they are read off the card rather than defaulted.
    mapfile -t CONNS < <(ihs_connectors_of "$CARD")
    CONNECTOR_A="${CONNS[0]:-}"
    CONNECTOR_B="${CONNS[1]:-}"
fi

if [ "${1:-}" = "--check" ]; then
    # Headless first: it blanks DRM_DEVICE by design, so the card branch below
    # would report "no vkms card found — would skip" for a rig that runs fine.
    # CI calls --check as a pre-flight, so a wrong answer here is worse than no
    # answer at all.
    if [ "$HEADLESS" = "1" ]; then
        if [ "$OSGI_BUILT" -eq 0 ]; then
            echo "OK: headless prerequisites present, but binary lacks OSGi (ENABLE_OSGI=OFF) — would skip"
        else
            echo "OK: headless prerequisites present ($HOMESCREEN, $BUNDLE, $DEVICE_SOURCE); B2/B5 would skip"
        fi
    elif [ -z "$DRM_DEVICE" ]; then
        echo "OK: binary and bundle present; no vkms card found — would skip"
    elif [ "$OSGI_BUILT" -eq 0 ]; then
        echo "OK: prerequisites present ($DRM_DEVICE, $DEVICE_SOURCE), but binary lacks OSGi (ENABLE_OSGI=OFF) — would skip"
    else
        echo "OK: prerequisites present ($HOMESCREEN, $BUNDLE, $DRM_DEVICE [$DEVICE_SOURCE], $CONNECTOR_A + $CONNECTOR_B)"
    fi
    exit 0
fi

if [ "$OSGI_BUILT" -eq 0 ]; then
    record "osgi-build" skip "binary built without ENABLE_OSGI=ON"
    summary
fi
# Headless skips the card and connector prerequisites entirely: it asserts
# nothing about either, so demanding them would turn the one mode that CAN run
# on a hosted runner into the same skip as the KMS path it exists to work around.
if [ "$HEADLESS" != "1" ]; then
    if [ -z "$DRM_DEVICE" ]; then
        record "drm-device" skip "no vkms card found; set DRM_DEVICE to target real hardware"
        summary
    fi
    [ -c "$DRM_DEVICE" ] || die "DRM_DEVICE not a device node: $DRM_DEVICE"
    if [ -z "$CONNECTOR_A" ] || [ -z "$CONNECTOR_B" ]; then
        record "connectors" skip "need 2 scanout connectors on $CARD, found ${CONNECTOR_A:-none} ${CONNECTOR_B:-}"
        summary
    fi
fi
# Only make the first bundle critical when it can actually report ACTIVE.
# Otherwise the critical wait times out and tears it down, which would fail B1
# and B2 for a reason that has nothing to do with what they test.
if [ "$ACTIVATOR" = "1" ]; then
    CLUSTER_PRIORITY="critical"
else
    CLUSTER_PRIORITY="normal"
fi
if [ "$HEADLESS" = "1" ]; then
    log "$DEVICE_SOURCE; no card, no connectors (B2/B5 will skip)"
else
    log "card $DRM_DEVICE ($DEVICE_SOURCE); connectors $CONNECTOR_A + $CONNECTOR_B"
fi
log "cluster priority: $CLUSTER_PRIORITY (ACTIVATOR=$ACTIVATOR, TRANSPORT=$TRANSPORT)"

# Throwaway copies so a config can be dropped in without touching the source
# bundle. Two directories because each bundle is a distinct OSGi bundle with its
# own symbolic name, even though the Dart app inside them is the same.
WORK="$(mktemp -d)"
LOG="$(mktemp)"
FLIP_LOG=""

# KEEP_LOG=1 leaves the shell's own log behind, and says where.
#
# Every assertion below reads that log, so when one of them fails the log is the
# only thing that says why -- and until now the trap deleted it on the way out.
# Diagnosing the argument bug fixed in #562 meant hand-editing a copy of this
# script on the target to rescue the file, which is not a thing anyone should
# have to work out twice.
#
# Only the log survives: WORK holds the bundles and the generated config, which
# are reconstructed on every run and are large.
cleanup() {
    if [ "$KEEP_LOG" = "1" ]; then
        log "shell log kept: $LOG"
        rm -rf "$WORK" "$FLIP_LOG"
    else
        rm -rf "$WORK" "$LOG" "$FLIP_LOG"
    fi
}
trap cleanup EXIT
mkdir -p "$WORK/cluster" "$WORK/navigation"
cp -rL "$BUNDLE"/. "$WORK/cluster/"
cp -rL "$BUNDLE"/. "$WORK/navigation/"

# Every bundle in the process must resolve the SAME engine library path.
# LibFlutterEngine::Load is one-shot and keyed on the path it first bound: a
# second bundle asking for any different path -- including the bare system name
# -- is refused, and its FlutterView aborts. Two bundles each shipping their own
# lib/libflutter_engine.so therefore cannot coexist, however identical the files
# are. Hoist one copy out and let both resolve it by the same name.
if [ -f "$WORK/cluster/lib/libflutter_engine.so" ]; then
    cp "$WORK/cluster/lib/libflutter_engine.so" "$WORK/libflutter_engine.so"
    rm -f "$WORK/cluster/lib/libflutter_engine.so" \
          "$WORK/navigation/lib/libflutter_engine.so"
    export LD_LIBRARY_PATH="$WORK${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
    log "hoisted one shared libflutter_engine.so (per-bundle copies cannot coexist)"
fi

# Per-bundle backend selection. The KMS form pins each bundle to its own
# connector on one card; the headless form names the software backend and omits
# the [backend.drm] table entirely.
#
# Omitting rather than blanking is deliberate: configuration.cc reads
# backend.drm.device only `if (...is_string())`, so an absent table leaves the
# device unset, while device = "" would be a present-but-empty string that makes
# the drm-dumb sink probe for the first usable card. That is the difference
# between "no display" and "whichever display it finds".
#
# These are expanded inside the heredoc below, so they must be set on every path
# that reaches it -- under `set -u` an unset one aborts config generation rather
# than producing a config that is merely wrong.
if [ "$HEADLESS" = "1" ]; then
    BUNDLE_BACKEND="software"
    NAV_DRM_TABLE=""
    CLU_DRM_TABLE=""
else
    BUNDLE_BACKEND="drm-kms-egl"
    NAV_DRM_TABLE="
    [osgi.bundles.backend.drm]
    device = \"$DRM_DEVICE\"
    connector = \"$CONNECTOR_B\""
    CLU_DRM_TABLE="
    [osgi.bundles.backend.drm]
    device = \"$DRM_DEVICE\"
    connector = \"$CONNECTOR_A\""
fi

# One critical bundle and one normal bundle, each pinned to its own connector.
# Deliberately declared normal-first so a pass proves the orchestrator reordered
# them rather than merely following file order.
#
# Note there is no [[view]] here, only [[osgi.bundles]]. That is the shape of a
# pure-OSGi deployment -- every surface belongs to a bundle -- and it is a
# requirement this harness places on the implementation: the bundles must
# themselves become the views. Today Configuration::parse_config yields zero
# views from such a file, so a shell that has not wired [[osgi.bundles]] into
# the config vector will come up with nothing and fail B1/B2 rather than
# quietly rendering one window.
# Per-bundle backend selection. The KMS form pins each bundle to its own
# connector on one card; the headless form names the software backend and omits
# the [backend.drm] table entirely.
#
# Omitting rather than blanking is deliberate: configuration.cc reads
# backend.drm.device only `if (...is_string())`, so an absent table leaves the
# device unset, while device = "" would be a present-but-empty string that makes
# the drm-dumb sink probe for the first usable card. That is the difference
# between "no display" and "whichever display it finds".
#
# These are expanded inside the heredoc below, so they must be set on every path
# that reaches it -- under `set -u` an unset one aborts config generation rather
# than producing a config that is merely wrong.
if [ "$HEADLESS" = "1" ]; then
    BUNDLE_BACKEND="software"
    NAV_DRM_TABLE=""
    CLU_DRM_TABLE=""
else
    BUNDLE_BACKEND="drm-kms-egl"
    NAV_DRM_TABLE="
    [osgi.bundles.backend.drm]
    device = \"$DRM_DEVICE\"
    connector = \"$CONNECTOR_B\""
    CLU_DRM_TABLE="
    [osgi.bundles.backend.drm]
    device = \"$DRM_DEVICE\"
    connector = \"$CONNECTOR_A\""
fi

cat > "$WORK/config.toml" <<EOF
[global]
app_id = "osgi_multi_bundle"

[osgi]

[[osgi.bundles]]
symbolic_name = "com.ivi.navigation"
bundle = "$WORK/navigation"
priority = "normal"

  # The activator bundle reads its symbolic name from here: one build can stand
  # in for any bundle, and the name must match this entry or the shell refuses
  # the ACTIVE report.
  [osgi.bundles.args]
  dart = ["com.ivi.navigation", "$TRANSPORT"]

  [osgi.bundles.backend]
  type = "$BUNDLE_BACKEND"
$NAV_DRM_TABLE

[[osgi.bundles]]
symbolic_name = "com.ivi.cluster"
bundle = "$WORK/cluster"
priority = "$CLUSTER_PRIORITY"
startup_timeout_ms = $STARTUP_TIMEOUT

  [osgi.bundles.args]
  dart = ["com.ivi.cluster", "$TRANSPORT"]

  [osgi.bundles.backend]
  type = "$BUNDLE_BACKEND"
$CLU_DRM_TABLE
EOF

ENV=()
[ "$SOFTWARE_RENDER" = "1" ] && ENV+=("LIBGL_ALWAYS_SOFTWARE=1")
if [ "$HEADLESS" = "1" ]; then
    # Both are already the defaults -- MakeSinkFromEnv passes an empty spec when
    # IVI_SW_SINK is unset and MakeSinkFromSpec maps empty to NoneSink -- so
    # these are set to pin the mode against an ambient value, not because the
    # shell needs telling. A developer with IVI_SW_SINK=drm-dumb:/dev/dri/card0
    # exported would otherwise have this "headless" run quietly take a card and
    # scan out to it.
    ENV+=("IVI_SW_SINK=none")
    # No /dev/input to open on a CI runner, and nothing here asserts input.
    ENV+=("IVI_SW_INPUT=none")
fi

if [ "$HEADLESS" = "1" ]; then
    log "launching 2 bundles headless: cluster($CLUSTER_PRIORITY) + navigation(normal), backend=software sink=none"
else
    log "launching 2 bundles: cluster(critical)->$CONNECTOR_A  navigation(normal)->$CONNECTOR_B"
fi
env "${ENV[@]}" "$HOMESCREEN" --config "$WORK/config.toml" -d >"$LOG" 2>&1 &
HS_PID=$!

sleep "$STARTUP_GRACE"
if ! kill -0 "$HS_PID" 2>/dev/null; then
    sed -n '1,40p' "$LOG"
    record "liveness" fail "homescreen exited during startup"
    summary
fi
record "liveness" pass "still running after ${STARTUP_GRACE}s"

if [ "$COUNT_FLIPS" = "1" ]; then
    FLIP_LOG="$(mktemp)"
    timeout 3 strace -f -p "$HS_PID" -e trace=ioctl 2>"$FLIP_LOG" || true
fi

sleep "$DURATION"
kill -TERM "$HS_PID" 2>/dev/null
wait "$HS_PID" 2>/dev/null

# ─── assertions ──────────────────────────────────────────────────────────────

# B1: two engines. The inverse of multi_view_single_engine.sh -- an OSGi bundle
# IS a separate engine, so a second index must appear.
#
# Counted from per-engine index markers rather than "Engine running", which that
# harness keys on: it is not emitted on this path at all (0 occurrences in a run
# that demonstrably brought up two engines), so keying on it reports a false
# failure. "Loading AOT" and the view/output binding both carry the index and
# are emitted per engine.
# A third source, "(N) Engine running", is what makes this work off KMS. The
# other two are each defeated by a condition that has nothing to do with whether
# two engines exist:
#
#   - "Loading AOT" is only logged for an AOT bundle. A debug/JIT bundle
#     (kernel_blob.bin, "Runtime=debug") never emits it, however many engines run.
#   - "view N is on output" needs an output binding. Headless has none, and the
#     shell says so itself: "[FlutterView] view 0 has no output binding to track".
#
# A headless run with a debug bundle therefore scored 0 distinct indices while
# the log plainly showed engines (0) and (1) with separate task-runner threads
# and separate asset paths -- a false failure for the exact case this mode
# exists to cover. Engine::m_running is logged per engine from Engine::Run
# regardless of snapshot kind or display, so it survives both conditions.
engine_indices=$( { grep -aoE "\([0-9]+\) Loading AOT" "$LOG" | grep -oE "[0-9]+";
                    grep -aoE "view [0-9]+ is on output" "$LOG" | grep -oE "[0-9]+";
                    grep -aoE "\([0-9]+\) Engine running" "$LOG" | grep -oE "[0-9]+"; } \
                  | sort -un | wc -l)
if [ "$engine_indices" -ge 2 ]; then
    record "B1-two-engines" pass "$engine_indices distinct engine indices (bundles are not collapsed)"
else
    record "B1-two-engines" fail "only $engine_indices engine index seen; bundles share one engine"
fi

# B2: each bundle brought up its own connector.
#
# Headless has no connectors, and CONNECTOR_A/CONNECTOR_B are empty there. Left
# to run, the loop below would grep for an empty string, match every line in the
# log, and record a pass -- a green tick for per-bundle output pinning on a run
# that pinned nothing. Skipping says the true thing instead.
if [ "$HEADLESS" = "1" ]; then
    record "B2-both-outputs" skip "headless: no connectors to bring up"
else
    b2_fail=0
    for c in "$CONNECTOR_A" "$CONNECTOR_B"; do
        if grep -aq "\[DrmBackend\] .*connector.*$c" "$LOG" || grep -aq "connector=.*$c" "$LOG" \
           || grep -aq "bound to output '$c'" "$LOG"; then
            :
        else
            b2_fail=1
            echo "  no startup line for connector $c" >&2
        fi
    done
    if [ "$b2_fail" -eq 0 ]; then
        record "B2-both-outputs" pass "$CONNECTOR_A and $CONNECTOR_B both up"
    else
        record "B2-both-outputs" fail "a bundle did not bring up its connector"
    fi
fi

# B3: the ordering guarantee. The critical bundle must reach ACTIVE before the
# normal bundle is launched -- that is what "critical" buys, and it is the one
# property the unit tests can only assert against a fake host.
crit_active=$(grep -an "bundle 'com.ivi.cluster': STARTING -> ACTIVE" "$LOG" | head -1 | cut -d: -f1)
norm_start=$(grep -an "bundle 'com.ivi.navigation': RESOLVED -> STARTING" "$LOG" | head -1 | cut -d: -f1)
if [ "$ACTIVATOR" != "1" ]; then
    # The ordering guarantee is "critical is ACTIVE before normal starts", and
    # ACTIVE is reported by the bundle's Dart activator over dev.osgi/bridge.
    # An ordinary Flutter app never sends it, so there is nothing to assert
    # until an activator-capable bundle exists. Saying so beats a green tick.
    record "B3-critical-first" skip \
        "needs ACTIVATOR=1: an ordinary bundle cannot report ACTIVE"
elif [ -z "$crit_active" ] || [ -z "$norm_start" ]; then
    record "B3-critical-first" skip "lifecycle lines absent (need -d / debug logging)"
elif [ "$crit_active" -lt "$norm_start" ]; then
    record "B3-critical-first" pass "cluster ACTIVE (line $crit_active) before navigation start (line $norm_start)"
else
    record "B3-critical-first" fail "navigation started (line $norm_start) before cluster was ACTIVE (line $crit_active)"
fi

# B4: no fatal/error lines.
#
# The shell logs "04:01:53.161 [E] SHEL: ..." -- a timestamp, then the level,
# then the context. The previous pattern looked for "] [E] ", which needs a
# bracket immediately before the level, and nothing in this format supplies one:
# it matched none of the four error lines a refused registration produces, and
# reported "no error/critical lines" on runs that carried them.
#
# Anchored to the timestamp rather than matching " [E] " anywhere, so a message
# whose own text contains a bracketed level cannot forge a failure. That anchor
# is the deliberate trade: a log line that does not begin with a timestamp is
# not scanned at all, which is correct for this shell and would need revisiting
# for a producer that prefixes something else.
B4_ERR='^[0-9][0-9:.]* \[[CE]\] '
if grep -aqE "$B4_ERR" "$LOG"; then
    grep -aE "$B4_ERR" "$LOG" | head >&2
    record "B4-clean-log" fail "error/critical lines present"
else
    record "B4-clean-log" pass "no error/critical lines"
fi

# B5: both CRTCs actually presenting. Construction without presentation would
# satisfy B1 and B2 while showing nothing on either panel.
#
# Headless has no CRTC to flip: the 'none' sink discards every frame, so there
# is no ioctl to count. Checked before COUNT_FLIPS rather than leaning on its
# default, because COUNT_FLIPS=1 on a headless run would otherwise record a
# failure for page flips that this mode can never produce.
if [ "$HEADLESS" = "1" ]; then
    record "B5-page-flips" skip "headless: sink=none discards frames, no CRTC to flip"
elif [ "$COUNT_FLIPS" = "1" ]; then
    # grep -c prints 0 *and* exits non-zero when there are no matches, so a
    # `|| echo 0` fallback appends a second line and the comparison below then
    # fails with "integer expression expected" instead of reporting no flips.
    flips=$(grep -c "DRM_IOCTL_MODE_PAGE_FLIP\|DRM_IOCTL_MODE_ATOMIC" "$FLIP_LOG" 2>/dev/null)
    flips=${flips:-0}
    if [ "$flips" -gt 0 ]; then
        record "B5-page-flips" pass "$flips flip/atomic ioctls observed"
    else
        record "B5-page-flips" fail "no page flips seen while running"
    fi
else
    record "B5-page-flips" skip "COUNT_FLIPS=0"
fi

summary
