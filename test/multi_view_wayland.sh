#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Toyota Connected North America

#
# multi_view_wayland.sh — validate that ONE Flutter engine drives TWO
# wl_surfaces on the wayland-egl (#963) or wayland-vulkan (#964) backend.
#
# A private headless weston gets a second output from a small test module
# (test/integration/multi_view_test/weston_module/second_output.c). One bundle
# is launched with a [[view.output]] entry per output; the harness asserts that
# one engine added view 1, that each view reports a display of its own, that
# both surfaces commit frames, and that the shell exits cleanly.
#
# Where the compositor places the windows is not asserted. weston's
# desktop-shell moves a fullscreen window to the default output on its second
# commit, and kiosk-shell places by app_id, so with either both windows end up
# on the first output. The surfaces still get their own configure, their own
# buffers and their own view; that is what this checks.
#
# Env:
#   HOMESCREEN     path to the homescreen binary (required); a BACKEND
#                  build with BUILD_COMPOSITOR=ON
#   BUNDLE         path to the multi_view_test bundle (required)
#   BACKEND        wayland-egl (default) or wayland-vulkan
#   WESTON         weston binary (default: weston on PATH)
#   SECOND_OUTPUT  prebuilt second_output.so (default: built here with cc and
#                  the libweston pkg-config module)
#   DURATION       seconds to run            (default 6)
#   STARTUP_GRACE  seconds before liveness   (default 3)
#   MIN_COMMITS    commits each surface must make (default 10)
#   KEEP_LOG       1 = keep the logs and say where (default 0)
#   MULTI_VIEW_PV_PRODUCER
#                  a built pv_bench producer (test/integration/pv_bench); the
#                  app then shows its platform view in view 1, and the harness
#                  asserts the producer's frames are reported presented (#965)
#                  and reports view 1's display clock (#966). That clock is
#                  live only when the compositor's presentation clock is
#                  CLOCK_MONOTONIC, which headless weston's is not; then the
#                  call must answer unsupported (-3) and nothing else
#   CYCLE_MS       with --hotplug: headless-2 is unplugged this long after
#                  weston starts and plugged back in as long after (default 3000)
#   FOCUS_MS       with --focus: how often the keyboard focus moves (default
#                  1000)
#   SEATS_MS       with --seats: how often the two seats take a step (default
#                  500)
#
# Args:
#   --check        verify prerequisites only, do not launch
#   --hotplug      also unplug headless-2 and plug it back in while running,
#                  and assert view 1 is removed and comes back on a new surface
#   --focus        also move a keyboard's focus to each window in turn and then
#                  away (#973), and assert each view gains and loses focus
#   --seats        also add two seats and drive their pointers, touches and
#                  keyboards at once (#897); assert the engine is sent each
#                  seat's pointer and contact as its own device, both pressed
#                  at the same time, a key held on both keyboards as one
#                  press, and the second seat's pointer removed when the seat
#                  goes
#
# With --hotplug the shell runs at swap interval 0 (IVI_WL_SWAP_INTERVAL=0).
# wayland-vulkan always runs view 0 in mailbox (IVI_VK_PRESENT_MODE) here: with
# the vsync path off, its FIFO swapchain presents about once a second on the
# headless backend.
# The headless backend's presentation clock is CLOCK_MONOTONIC_RAW, which
# turns the vsync path off and leaves view 0 at interval 1; when the returning
# window maps over view 0 (see above), view 0 gets no frame callbacks and its
# swap blocks every view. On a compositor with a usable clock view 0 is at
# interval 0 already.
set -uo pipefail

CHECK_ONLY=0
HOTPLUG=0
FOCUS=0
SEATS=0
for arg in "$@"; do
  case "$arg" in
    --check) CHECK_ONLY=1 ;;
    --hotplug) HOTPLUG=1 ;;
    --focus) FOCUS=1 ;;
    --seats) SEATS=1 ;;
    *) echo "unknown argument: $arg" >&2; exit 2 ;;
  esac
done

HOMESCREEN="${HOMESCREEN:-}"
BUNDLE="${BUNDLE:-}"
BACKEND="${BACKEND:-wayland-egl}"
WESTON="${WESTON:-$(command -v weston || true)}"
SECOND_OUTPUT="${SECOND_OUTPUT:-}"
CYCLE_MS="${CYCLE_MS:-3000}"
FOCUS_MS="${FOCUS_MS:-1000}"
SEATS_MS="${SEATS_MS:-500}"
if [ "$SEATS" = "1" ]; then
  # Nine steps, after the window maps.
  DURATION="${DURATION:-$(( (9 * SEATS_MS) / 1000 + 5 ))}"
fi
if [ "$FOCUS" = "1" ]; then
  # Three rounds of: the first window, the second, none.
  DURATION="${DURATION:-$(( (9 * FOCUS_MS) / 1000 + 2 ))}"
fi
if [ "${HOTPLUG:-0}" = "1" ]; then
  # Past the replug, with time for the returning view to present.
  DURATION="${DURATION:-$(( (2 * CYCLE_MS) / 1000 + 4 ))}"
fi
DURATION="${DURATION:-6}"
STARTUP_GRACE="${STARTUP_GRACE:-3}"
MIN_COMMITS="${MIN_COMMITS:-10}"
# Read inside the EXIT trap: under `set -u` it needs a default here.
KEEP_LOG="${KEEP_LOG:-0}"

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MODULE_SRC="$HERE/integration/multi_view_test/weston_module/second_output.c"

die() { echo "FAIL: $*" >&2; exit 1; }
note() { echo "  $*"; }

[ -n "$HOMESCREEN" ] || die "set HOMESCREEN to the homescreen binary"
[ -x "$HOMESCREEN" ] || die "HOMESCREEN not executable: $HOMESCREEN"
[ -n "$BUNDLE" ] || die "set BUNDLE to the multi_view_test bundle dir"
[ -d "$BUNDLE" ] || die "BUNDLE not a directory: $BUNDLE"
[ -n "$WESTON" ] && [ -x "$WESTON" ] || die "no weston; set WESTON"
case "$BACKEND" in
  wayland-egl) BACKEND_TAG='\[WaylandEglBackend\] view' ;;
  wayland-vulkan) BACKEND_TAG='\[WaylandVulkanBackend\] view' ;;
  *) die "BACKEND must be wayland-egl or wayland-vulkan, not $BACKEND" ;;
esac
if [ "$(strings "$HOMESCREEN" | grep -c "$BACKEND_TAG")" -eq 0 ]; then
  die "binary has no per-view $BACKEND surfaces; build $BACKEND with BUILD_COMPOSITOR=ON"
fi

WORK="$(mktemp -d)"
cleanup() {
  [ -n "${WESTON_PID:-}" ] && kill -TERM "$WESTON_PID" 2>/dev/null && wait "$WESTON_PID" 2>/dev/null
  if [ "$KEEP_LOG" = "1" ]; then
    note "logs kept in $WORK"
  else
    rm -rf "$WORK"
  fi
  return 0
}
trap cleanup EXIT

if [ -z "$SECOND_OUTPUT" ]; then
  LIBWESTON="$(pkg-config --list-all 2>/dev/null | awk '/^libweston-[0-9]+ /{print $1}' | sort -V | tail -1)"
  [ -n "$LIBWESTON" ] || die "no libweston pkg-config module to build the test module; set SECOND_OUTPUT"
  SECOND_OUTPUT="$WORK/second_output.so"
  # shellcheck disable=SC2046
  cc -shared -fPIC -Wno-attributes -o "$SECOND_OUTPUT" "$MODULE_SRC" \
     $(pkg-config --cflags --libs "$LIBWESTON") \
    || die "could not build $MODULE_SRC"
fi
[ -f "$SECOND_OUTPUT" ] || die "SECOND_OUTPUT not a file: $SECOND_OUTPUT"

if [ "$CHECK_ONLY" = "1" ]; then
  echo "OK: prerequisites present ($HOMESCREEN, $BUNDLE, $WESTON, $SECOND_OUTPUT)"
  exit 0
fi

# A private compositor: its own runtime dir and socket, nothing shared with a
# desktop session.
export XDG_RUNTIME_DIR="$WORK/run"
mkdir -m 0700 "$XDG_RUNTIME_DIR"
SOCKET="ihs-multi-view-$$"
printf '[core]\nidle-time=0\n' > "$WORK/weston.ini"
if [ "$HOTPLUG" = "1" ]; then
  export SECOND_OUTPUT_CYCLE_MS="$CYCLE_MS"
fi
if [ "$FOCUS" = "1" ]; then
  export SECOND_OUTPUT_FOCUS_MS="$FOCUS_MS"
fi
if [ "$SEATS" = "1" ]; then
  export SECOND_OUTPUT_SEATS_MS="$SEATS_MS"
  export MULTI_VIEW_INPUT_LOG=1
fi
"$WESTON" --backend=headless --renderer=gl --shell=kiosk \
  --config="$WORK/weston.ini" --socket="$SOCKET" \
  --modules="$SECOND_OUTPUT" >"$WORK/weston.log" 2>&1 &
WESTON_PID=$!
for _ in $(seq 50); do
  [ -S "$XDG_RUNTIME_DIR/$SOCKET" ] && break
  sleep 0.1
done
[ -S "$XDG_RUNTIME_DIR/$SOCKET" ] || { cat "$WORK/weston.log"; die "weston did not come up"; }
grep -q "created headless-2" "$WORK/weston.log" \
  || { cat "$WORK/weston.log"; die "the test module did not add headless-2"; }

mkdir "$WORK/bundle"
cp -rL "$BUNDLE"/. "$WORK/bundle/"
cat > "$WORK/bundle/config.toml" <<EOF
[global]
app_id = "multi_view_test"

[[view]]
fullscreen = true

  [view.backend]
  type = "$BACKEND"

  [[view.output]]
  wl_name = "headless"

  [[view.output]]
  wl_name = "headless-2"
EOF

LOG="$WORK/shell.log"
echo "launching one engine ($BACKEND) -> headless + headless-2 on a private weston"
SHELL_ENV=()
if [ "$BACKEND" = "wayland-vulkan" ]; then
  # The headless clock turns the vsync path off, and view 0's FIFO swapchain
  # then presents about once a second here (with or without added views).
  SHELL_ENV=(IVI_VK_PRESENT_MODE=mailbox)
fi
if [ "$HOTPLUG" = "1" ]; then
  echo "  headless-2 goes away after ${CYCLE_MS} ms and comes back after as long again"
  SHELL_ENV+=(IVI_WL_SWAP_INTERVAL=0)
fi
env "${SHELL_ENV[@]}" WAYLAND_DISPLAY="$SOCKET" WAYLAND_DEBUG=client \
  PV_BENCH_VIEW_CLOCK=1 "$HOMESCREEN" -b "$WORK/bundle" >"$LOG" 2>&1 &
HS_PID=$!

sleep "$STARTUP_GRACE"
kill -0 "$HS_PID" 2>/dev/null || { grep -av '^\[' "$LOG" | head -40; die "homescreen exited during startup"; }
sleep "$DURATION"
kill -TERM "$HS_PID" 2>/dev/null
exited=0
for _ in $(seq 20); do
  kill -0 "$HS_PID" 2>/dev/null || { exited=1; break; }
  sleep 0.5
done

fail=0

# 1. A clean exit on SIGTERM.
if [ "$exited" -eq 0 ]; then
  echo "FAIL: homescreen did not exit within 10 s of SIGTERM" >&2
  kill -TERM "$WESTON_PID" 2>/dev/null  # drops its connection, which unblocks it
  wait "$HS_PID" 2>/dev/null
  fail=1
else
  wait "$HS_PID"
  rc=$?
  if [ "$rc" -eq 0 ]; then note "clean exit"; else echo "FAIL: exit status $rc" >&2; fail=1; fi
fi

# 2. One engine, and view 1 added to it.
engine_count=$(grep -aoE "\([0-9]+\) (Loading AOT|Runtime=debug)" "$LOG" \
               | grep -oE "^\(?[0-9]+" | tr -d '(' | sort -un | grep -c . || true)
if [ "${engine_count:-0}" -ne 1 ]; then
  echo "FAIL: ${engine_count:-0} engine(s) started; expected exactly one" >&2; fail=1
else
  note "single engine"
fi
if grep -aqE "AddView id=1 .* result=0" "$LOG"; then
  note "$(grep -aoE 'AddView id=1 .*' "$LOG" | head -1)"
else
  echo "FAIL: no successful AddView for view 1" >&2; fail=1
fi

# 3. Each view on a display of its own.
reports=$(grep -aoE "multi_view_test view [0-9]+ .*" "$LOG" \
          | awk '{ last[$3] = $0 } END { for (v in last) print last[v] }' || true)
views=$(printf '%s\n' "$reports" | grep -c "view" || true)
displays=$(printf '%s\n' "$reports" | grep -oE " display [0-9]+ " | sort -u | grep -c . || true)
if printf '%s\n' "$reports" | grep -q "THREW"; then
  echo "FAIL: a view could not find its display:" >&2
  printf '%s\n' "$reports" | grep "THREW" >&2; fail=1
elif [ "${views:-0}" -lt 2 ]; then
  echo "FAIL: the app reported ${views:-0} view(s); expected 2" >&2; fail=1
elif [ "${displays:-0}" -ne "$views" ]; then
  echo "FAIL: $views views on $displays display(s); each needs its own:" >&2
  printf '%s\n' "$reports" >&2; fail=1
else
  printf '%s\n' "$reports" | sed 's/^/  /'
fi

# 4. Both surfaces present: two wl_surfaces each attach and commit a buffer at
# least MIN_COMMITS times. EGL's own attach/commit pairs, so a cursor surface
# does not count.
busy=$(grep -aoE "wl_surface#[0-9]+\.attach\(wl_buffer" "$LOG" \
       | sort | uniq -c | awk -v m="$MIN_COMMITS" '$1 >= m' | wc -l)
if [ "${busy:-0}" -ge 2 ]; then
  note "surfaces presenting: $(grep -aoE 'wl_surface#[0-9]+\.attach\(wl_buffer' "$LOG" | sort | uniq -c | awk -v m="$MIN_COMMITS" '$1 >= m {printf "%s x%s  ", $2, $1}')"
else
  echo "FAIL: $busy surface(s) presented $MIN_COMMITS+ frames; expected 2" >&2; fail=1
fi

# 5. With --hotplug: view 1 left with its output, came back with it, and the
# surface it came back on presents.
if [ "$HOTPLUG" = "1" ]; then
  grep -q "unplugged headless-2" "$WORK/weston.log" \
    && grep -q "plugged headless-2 back in" "$WORK/weston.log" \
    || { echo "FAIL: the test module did not cycle headless-2" >&2; fail=1; }
  if grep -aq "view 1: its output went away; removing it" "$LOG"; then
    note "view 1 removed with its output"
  else
    echo "FAIL: view 1 was not removed when headless-2 went away" >&2; fail=1
  fi
  adds=$(grep -acE "AddView id=1 .* result=0" "$LOG" || true)
  if [ "${adds:-0}" -ge 2 ]; then
    note "view 1 added again ($adds AddViews)"
  else
    echo "FAIL: view 1 was not added back when headless-2 returned" >&2; fail=1
  fi
  last=$(grep -aoE "wl_surface#[0-9]+\.attach\(wl_buffer" "$LOG" \
         | grep -oE "#[0-9]+" | sort -t'#' -k2n -u | tail -1)
  last_n=$(grep -acE "wl_surface${last}\.attach\(wl_buffer" "$LOG" || true)
  if [ "${last_n:-0}" -ge "$MIN_COMMITS" ]; then
    note "returning surface wl_surface$last presented $last_n frames"
  else
    echo "FAIL: the returning surface presented ${last_n:-0} frames" >&2; fail=1
  fi
fi

# 6. With a producer: the platform view is in view 1 and its frames are
# reported presented (the producer logs both rates once a second). The best
# second, not the last: with --hotplug the returning window maps over view 0
# (see above), and the engine then draws at the app's own 10 Hz tick.
if [ -n "${MULTI_VIEW_PV_PRODUCER:-}" ]; then
  if grep -aq "multi_view_test platform view in view 1" "$LOG"; then
    rate=$(grep -aoE "[0-9.]+ presented/s" "$LOG" | cut -d' ' -f1 \
           | sort -n | tail -1)
    if awk -v r="${rate:-0}" 'BEGIN { exit !(r >= 10) }'; then
      note "platform view in view 1: ${rate} presented/s"
    else
      echo "FAIL: the platform view in view 1 reported ${rate:-no} presented/s" >&2
      fail=1
    fi
  else
    echo "FAIL: the app put no platform view in view 1 (producer not loaded?)" >&2
    fail=1
  fi
  clock=$(grep -aoE "view 1 clock: .*" "$LOG" | tail -1 || true)
  period=$(printf '%s\n' "$clock" | grep -oE "period [0-9.]+" | cut -d' ' -f2)
  if [ -n "$period" ] && awk -v p="$period" 'BEGIN { exit !(p >= 5 && p <= 50) }'; then
    note "$clock"
  elif [ "$clock" = "view 1 clock: rc=-3" ]; then
    note "view 1 clock: unsupported here (presentation clock not monotonic)"
  else
    echo "FAIL: view 1's clock: ${clock:-nothing logged}" >&2
    fail=1
  fi
fi

# 6b. With --focus: each view gained focus when the keyboard entered its
# window and lost it when the keyboard left, more than once.
if [ "$FOCUS" = "1" ]; then
  grep -q "keyboard focus on window 2 of 2" "$WORK/weston.log" \
    || { echo "FAIL: the test module did not focus the second window" >&2; fail=1; }
  for v in 0 1; do
    got=$(grep -ac "multi_view_test focus view $v focused" "$LOG" || true)
    lost=$(grep -ac "multi_view_test focus view $v unfocused" "$LOG" || true)
    if [ "${got:-0}" -ge 2 ] && [ "${lost:-0}" -ge 2 ]; then
      note "view $v focused $got times, unfocused $lost times"
    else
      echo "FAIL: view $v focused ${got:-0} times, unfocused ${lost:-0} times" >&2
      fail=1
    fi
  done
fi

# 6c. With --seats: seat-a's devices are numbered from 0 and seat-b's from
# 65536 (seat_devices.h). Each pointer went down before either came up, each
# touch the same, KEY_A held on both keyboards went down and up once, and
# seat-b's pointer was removed when the seat went.
if [ "$SEATS" = "1" ]; then
  grep -q "seat-b released" "$WORK/weston.log" \
    || { echo "FAIL: the test module did not finish its steps" >&2; fail=1; }
  line() {  # first line number of a pattern in the app's input lines
    grep -an "multi_view_test input .*$1" "$LOG" | head -1 | cut -d: -f1
  }
  for kind in mouse touch; do
    for dev in 0 65536; do
      for ev in down up; do
        if [ -z "$(line "$kind device $dev $ev")" ]; then
          echo "FAIL: no $ev for $kind device $dev" >&2
          fail=1
        fi
      done
    done
    downs=$(( $(line "$kind device 0 down") + 0 ))
    downs_b=$(( $(line "$kind device 65536 down") + 0 ))
    first_up=$(grep -an "multi_view_test input .*$kind device .* up" "$LOG" \
      | head -1 | cut -d: -f1)
    if [ "$downs" -gt 0 ] && [ "$downs_b" -gt 0 ] && [ -n "$first_up" ] \
      && [ "$downs" -lt "$first_up" ] && [ "$downs_b" -lt "$first_up" ]; then
      note "$kind: both seats down at once"
    else
      echo "FAIL: $kind: the two seats were not down at once" >&2
      fail=1
    fi
  done
  key_downs=$(grep -ac "multi_view_test key down 0x70004" "$LOG" || true)
  key_ups=$(grep -ac "multi_view_test key up 0x70004" "$LOG" || true)
  if [ "${key_downs:-0}" -eq 1 ] && [ "${key_ups:-0}" -eq 1 ]; then
    note "KEY_A on two keyboards: one down, one up"
  else
    echo "FAIL: KEY_A on two keyboards: ${key_downs:-0} downs, ${key_ups:-0} ups" >&2
    fail=1
  fi
  if [ -z "$(line "mouse device 65536 removed")" ]; then
    echo "FAIL: seat-b's pointer was not removed with its seat" >&2
    fail=1
  fi
  if grep -aqE "Failed assertion|EXCEPTION CAUGHT" "$LOG"; then
    echo "FAIL: the framework reported an error:" >&2
    grep -aE "Failed assertion|EXCEPTION CAUGHT" "$LOG" | head -5 >&2
    fail=1
  fi
fi

# 7. No errors.
if grep -aqE '^[0-9][0-9:.]* \[[CE]\] ' "$LOG"; then
  echo "FAIL: error/critical log lines:" >&2
  grep -aE '^[0-9][0-9:.]* \[[CE]\] ' "$LOG" | head >&2
  fail=1
fi

if [ "$fail" -ne 0 ]; then
  echo "--- shell log (non-protocol, last 40 lines) ---" >&2
  grep -av '^\[' "$LOG" | tail -40 >&2
  exit 1
fi
if [ "$HOTPLUG" = "1" ]; then
  echo "PASS: one engine, two views, view 1 followed its output out and back"
elif [ "$FOCUS" = "1" ]; then
  echo "PASS: one engine, two views, focus followed the keyboard"
elif [ "$SEATS" = "1" ]; then
  echo "PASS: one engine, two views, two seats at once"
else
  echo "PASS: one engine, two views, two surfaces"
fi
