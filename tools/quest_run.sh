#!/usr/bin/env bash
# One-call Quest 3 test run: keep-awake, props, launch, logcat capture, cleanup, validity summary.
#
# usage: tools/quest_run.sh --name A1i [--headset off|worn] [--guardian pause|keep] [--prop KEY=VALUE ...]
#                           [--clear-prop KEY ...] [--extras "-e unity -force-gles"]
#                           [--secs 100] [--grep 'regex'] [--no-cleanup]
#
#   --name      run name; log goes to build/logs/m2.2<name>.log (required)
#   --headset   off: headset not worn; worn (default): user wearing it (affects the validity check).
#   --guardian  pause (default): debug.oculus.guardian_pause=1 for the run, restored after, worn or not
#               (user decision: seated desk testing). keep: leave Guardian on; refuses if it is paused.
#   --prop      setprop KEY=VALUE before launch (repeatable). Cleared again in cleanup,
#               except debug.zomg.hotload, which is left as set.
#   --clear-prop  clear KEY before launch (repeatable)
#   --extras    extra arguments for `am start` (default none)
#   --secs      seconds to capture after launch (default 100)
#   --grep      extended regex; matching lines from the game PID are printed (max 80)
#   --no-cleanup  skip cleanup (leaves props, guardian_pause and keep-awake in place)
#
# Serial: $ANDROID_SERIAL, else the project Quest 3 (2G0YC5ZFCB025C). Every adb call uses -s.
# Total runtime is about 25 s + --secs: give the calling tool a timeout above that.
# Exit: 0 valid, 2 INVALID, 3 data wiped (firstInstallTime changed), 1 error.
# Never uninstalls, clears data, deletes device files, reads keys/ or pushes assets.
# Call it directly (tools/quest_run.sh ...). Do not run it with zsh or source it: it needs bash.
# --secs is capped at 540. --prop/--clear-prop refuse debug.oculus.* (use --guardian for guardian_pause).
# --extras accepts only letters, digits, space and _ . , : / = + -. One run at a time (lock dir).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PKG=com.ninjakiwi.bloonstd6
ACTIVITY=com.unity3d.player.UnityPlayerActivity
SERIAL="${ANDROID_SERIAL:-2G0YC5ZFCB025C}"

NAME=""; HEADSET=worn; GUARDIAN=pause; EXTRAS=""; SECS=100; GREP_RE=""; NO_CLEANUP=0
PROP_ARGS=(); CLEAR_ARGS=()

usage() { sed -n '2,/^set -euo/p' "$0" | sed '$d' | sed 's/^# \{0,1\}//'; }
die() { echo "[quest_run] ERROR: $*" >&2; exit 1; }
log() { echo "[quest_run] $*" >&2; }

while [ $# -gt 0 ]; do
  case "$1" in
    --name) [ $# -ge 2 ] || die "--name needs a value"; NAME="$2"; shift 2 ;;
    --headset) [ $# -ge 2 ] || die "--headset needs a value"; HEADSET="$2"; shift 2 ;;
    --guardian) [ $# -ge 2 ] || die "--guardian needs a value"; GUARDIAN="$2"; shift 2 ;;
    --prop) [ $# -ge 2 ] || die "--prop needs KEY=VALUE"; PROP_ARGS+=("$2"); shift 2 ;;
    --clear-prop) [ $# -ge 2 ] || die "--clear-prop needs KEY"; CLEAR_ARGS+=("$2"); shift 2 ;;
    --extras) [ $# -ge 2 ] || die "--extras needs a value"; EXTRAS="$2"; shift 2 ;;
    --secs) [ $# -ge 2 ] || die "--secs needs a value"; SECS="$2"; shift 2 ;;
    --grep) [ $# -ge 2 ] || die "--grep needs a regex"; GREP_RE="$2"; shift 2 ;;
    --no-cleanup) NO_CLEANUP=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) die "unknown argument: $1 (see --help)" ;;
  esac
done

[ -n "$NAME" ] || die "--name is required"
case "$NAME" in *[!A-Za-z0-9_.-]*) die "--name may only contain letters, digits, _ . -" ;; esac
case "$HEADSET" in off|worn) ;; *) die "--headset must be off or worn" ;; esac
case "$GUARDIAN" in pause|keep) ;; *) die "--guardian must be pause or keep" ;; esac
case "$SECS" in ''|*[!0-9]*) die "--secs must be a whole number" ;; esac
[ "${#SECS}" -le 4 ] || die "--secs is too long (max 540)"
SECS=$((10#$SECS))
[ "$SECS" -le 540 ] || die "--secs max is 540 (got $SECS)"
case "$EXTRAS" in *[!A-Za-z0-9\ _.,:/=+-]*) die "--extras may only contain letters, digits, space and _ . , : / = + -" ;; esac

# Property keys: start with a letter, [A-Za-z0-9_.-] only, never debug.oculus.* (guardian_pause is --guardian's job).
check_key() {
  case "$1" in [A-Za-z]*) ;; *) die "bad property key '$1' (must start with a letter)" ;; esac
  case "$1" in *[!A-Za-z0-9_.-]*) die "bad property key '$1'" ;; esac
  case "$(printf '%s' "$1" | tr 'A-Z' 'a-z')" in
    debug.oculus.*) die "property '$1' is refused: debug.oculus.* is managed only through --guardian" ;;
  esac
}

# Validate props (bash 3.2 safe: guard empty arrays under set -u).
SET_KEYS=()
for kv in ${PROP_ARGS[@]+"${PROP_ARGS[@]}"}; do
  case "$kv" in *=*) ;; *) die "--prop '$kv' is not KEY=VALUE" ;; esac
  k="${kv%%=*}"; v="${kv#*=}"
  check_key "$k"
  case "$v" in *\'*) die "property value for $k must not contain a single quote" ;; esac
  SET_KEYS+=("$k")
done
for k in ${CLEAR_ARGS[@]+"${CLEAR_ARGS[@]}"}; do
  check_key "$k"
done

A() { adb -s "$SERIAL" "$@"; }
sh_() { A shell "$1" | tr -d '\r'; }          # one remote command string, CRs stripped
getprop_() { sh_ "getprop $1" || true; }
pids_() { sh_ "pidof $PKG" || true; }
tosec() { local h m s; IFS=: read -r h m s <<<"${1%%.*}"; echo $((10#$h * 3600 + 10#$m * 60 + 10#$s)); }
first_install() { sh_ "dumpsys package $PKG | grep firstInstallTime" | head -n1 | sed 's/^[[:space:]]*//' || true; }

LOGDIR="$ROOT/build/logs"
LOG="$LOGDIR/m2.2$NAME.log"
DUMP="$LOGDIR/m2.2$NAME.dump.log"
mkdir -p "$LOGDIR"

# Single-run lock; stale if the recorded PID is gone.
LOCK="$LOGDIR/.quest_run.lock"; LOCK_HELD=0
if ! mkdir "$LOCK" 2>/dev/null; then
  OLD_PID="$(cat "$LOCK/pid" 2>/dev/null || true)"
  case "$OLD_PID" in ''|*[!0-9]*) OLD_PID="" ;; esac
  if [ -n "$OLD_PID" ] && kill -0 "$OLD_PID" 2>/dev/null; then
    die "another quest_run is running (pid $OLD_PID, lock $LOCK)"
  fi
  log "WARNING: stale lock $LOCK (pid '${OLD_PID:-unknown}' not running); taking it over"
  rm -rf "$LOCK"
  mkdir "$LOCK" 2>/dev/null || die "could not take over lock $LOCK"
fi
LOCK_HELD=1
echo "$$" >"$LOCK/pid"

DEVICE_OK=0
CAP_PID=""; GUARD_SET=0; GUARD_PREV=""; CLEANED=0; SUMMARY_DONE=0; CLEANUP_NOTE="skipped (--no-cleanup)"

stop_capture() {
  if [ -n "$CAP_PID" ]; then
    kill "$CAP_PID" 2>/dev/null || true
    wait "$CAP_PID" 2>/dev/null || true
    CAP_PID=""
  fi
}

cleanup() {
  [ "$CLEANED" = 1 ] && return 0
  CLEANED=1
  set +e
  stop_capture
  if [ "$DEVICE_OK" != 1 ]; then
    CLEANUP_NOTE="skipped (device not verified)"
    return 0
  fi
  if [ "$NO_CLEANUP" = 1 ]; then
    log "--no-cleanup: leaving keep-awake, guardian_pause and props as they are"
    return 0
  fi
  local note="" k val
  A shell am broadcast -a com.oculus.vrpowermanager.automation_disable >/dev/null 2>&1 \
    && note="automation_disable sent" || note="automation_disable FAILED"
  if [ "$GUARD_SET" = 1 ]; then
    if [ -n "$GUARD_PREV" ]; then
      A shell "setprop debug.oculus.guardian_pause '$GUARD_PREV'" >/dev/null 2>&1
    else
      A shell "setprop debug.oculus.guardian_pause ''" >/dev/null 2>&1
    fi
    note="$note; guardian_pause=[$(getprop_ debug.oculus.guardian_pause)]"
  fi
  for k in ${SET_KEYS[@]+"${SET_KEYS[@]}"}; do
    [ "$k" = debug.zomg.hotload ] && continue
    A shell "setprop $k ''" >/dev/null 2>&1
  done
  A shell am force-stop "$PKG" >/dev/null 2>&1
  for k in ${SET_KEYS[@]+"${SET_KEYS[@]}"}; do
    val="$(getprop_ "$k")"
    note="$note; $k=[$val]"
  done
  CLEANUP_NOTE="$note"
  log "cleanup: $note"
}

on_exit() {
  local rc=$?
  trap '' INT TERM HUP
  trap - EXIT
  cleanup
  if [ "$LOCK_HELD" = 1 ]; then rm -rf "$LOCK"; LOCK_HELD=0; fi
  if [ "$SUMMARY_DONE" != 1 ] && [ "$rc" -ne 0 ]; then rc=1; fi
  exit "$rc"
}
trap on_exit EXIT
trap 'exit 1' INT TERM HUP

# ---- 1. device checks ----
command -v adb >/dev/null || die "adb not found"
STATE="$(A devices | awk -v s="$SERIAL" '$1 == s {print $2}' || true)"
[ "$STATE" = device ] || die "serial $SERIAL is '${STATE:-absent}' in 'adb devices' (need 'device')"
MODEL="$(getprop_ ro.product.model)"
case "$MODEL" in *Quest*) ;; *) die "device model '$MODEL' is not a Quest; check ANDROID_SERIAL" ;; esac
INSTALL_BEFORE="$(first_install)"
[ -n "$INSTALL_BEFORE" ] || die "$PKG is not installed (no firstInstallTime)"
DEVICE_OK=1
log "device $SERIAL ($MODEL); $INSTALL_BEFORE"

# ---- 2. keep-awake / guardian ----
GUARD_PREV="$(getprop_ debug.oculus.guardian_pause)"
case "$GUARD_PREV" in ''|0|1) ;; *) die "debug.oculus.guardian_pause has unexpected value '$GUARD_PREV' (expected empty, 0 or 1); fix it by hand" ;; esac
A shell am broadcast -a com.oculus.vrpowermanager.prox_close >/dev/null || die "prox_close broadcast failed"
# Guardian is paused for every run unless --guardian keep (user decision 2026-11-27: seated desk
# testing; the headset on the desk sits outside the boundary and pauses the game).
if [ "$GUARDIAN" = pause ]; then
  if [ "$GUARD_PREV" = 1 ]; then
    log "WARNING: leftover debug.oculus.guardian_pause=1 from an earlier run; will restore it to empty"
    GUARD_PREV=""
  fi
  GUARD_SET=1
  A shell "setprop debug.oculus.guardian_pause 1"
elif [ -n "$GUARD_PREV" ]; then
  die "--guardian keep but debug.oculus.guardian_pause is '$GUARD_PREV'; clear it first (adb shell \"setprop debug.oculus.guardian_pause ''\")"
fi

# ---- 3. props ----
for kv in ${PROP_ARGS[@]+"${PROP_ARGS[@]}"}; do
  A shell "setprop ${kv%%=*} '${kv#*=}'"
done
for k in ${CLEAR_ARGS[@]+"${CLEAR_ARGS[@]}"}; do
  A shell "setprop $k ''"
done
PROP_LINES=""
for k in ${SET_KEYS[@]+"${SET_KEYS[@]}"} ${CLEAR_ARGS[@]+"${CLEAR_ARGS[@]}"} debug.oculus.guardian_pause; do
  PROP_LINES="$PROP_LINES  $k=[$(getprop_ "$k")]"$'\n'
done
log "props after set:"$'\n'"$PROP_LINES"

# ---- 4. launch and capture ----
A shell am force-stop "$PKG"
for _ in $(seq 1 15); do [ -z "$(pids_)" ] && break; sleep 1; done
[ -z "$(pids_)" ] || die "$PKG still running 15 s after force-stop"
sleep 10 & wait $!
A logcat -G 16M || log "logcat -G failed (continuing)"
A logcat -c
: > "$LOG"; rm -f "$DUMP"
adb -s "$SERIAL" logcat -v threadtime >"$LOG" 2>/dev/null &
CAP_PID=$!
sleep 1
kill -0 "$CAP_PID" 2>/dev/null || die "logcat capture did not start"
LAUNCH_TS="$(sh_ 'date +%H:%M:%S')"
START_OUT="$(A shell "am start -n $PKG/$ACTIVITY $EXTRAS" 2>&1)" || die "am start failed: $START_OUT"
if printf '%s\n' "$START_OUT" | grep -q 'Error'; then die "am start reported an error: $START_OUT"; fi
log "launched at $LAUNCH_TS; capturing $SECS s to $LOG"
START_PID=""
T0=$SECONDS
while [ $((SECONDS - T0)) -lt 20 ] && [ $((SECONDS - T0)) -lt "$SECS" ]; do
  START_PID="$(pids_ | awk '{print $1}')"
  [ -n "$START_PID" ] && break
  sleep 1
done
REMAIN=$((SECS - (SECONDS - T0)))
if [ "$REMAIN" -gt 0 ]; then sleep "$REMAIN" & wait $!; fi  # interruptible: traps run during the wait
END_PIDS="$(pids_)"
END_TS="$(sh_ 'date +%H:%M:%S')"
stop_capture

FILE="$LOG"
LAST_TS="$(grep -a -E '^[0-9]{2}-[0-9]{2} [0-9:.]+' "$LOG" | tail -n1 | awk '{print $2}' || true)"
EARLY=0
if [ -z "$LAST_TS" ]; then
  EARLY=1
else
  GAP=$(( ( $(tosec "$END_TS") - $(tosec "$LAST_TS") + 86400 ) % 86400 ))
  [ "$GAP" -gt 15 ] && EARLY=1
fi
if [ "$EARLY" = 1 ]; then
  log "capture ended early (last ts '${LAST_TS:-none}', end $END_TS); dumping logcat -d to $DUMP"
  A logcat -d -v threadtime >"$DUMP" 2>/dev/null || true
  FILE="$DUMP"
fi

# ---- 5. cleanup ----
INSTALL_AFTER="$(first_install)"
cleanup
[ -n "$INSTALL_AFTER" ] || die "could not read firstInstallTime after the run (unknown; not a wipe verdict); check the device by hand"

# ---- 6. summary ----
P="$START_PID"
[ -n "$P" ] || P="$(awk '/ I zomg/ {print $3; exit}' "$FILE" 2>/dev/null || true)"
cnt() { grep -a -c -E -e "$1" "$FILE" || true; }
pcnt() { awk -v pid="$P" '$3 == pid' "$FILE" | grep -a -c -E -e "$1" || true; }
sigcnt() { grep -a -E -e "$1" "$FILE" | awk -v pid="$P" -v p2="pid: $P," '$3 == pid || index($0, p2)' | wc -l | tr -d ' '; }
ts_of() { awk '{print $1" "$2}'; }

FIRST_TS="$(grep -a -m1 -E '^[0-9]{2}-[0-9]{2} [0-9:.]+' "$FILE" | ts_of || true)"
LAST_FULL="$(grep -a -E '^[0-9]{2}-[0-9]{2} [0-9:.]+' "$FILE" | tail -n1 | ts_of || true)"
N_DOFF="$(cnt 'doffed')"
N_OFF="$(cnt 'screen is: OFF')"
N_ON="$(cnt 'screen is: ON')"
N_BG="$(cnt 'App backgrounded')"
N_PAUSE="$(cnt 'pause the Unity Engine')"
BG_NOTE="n/a"; BG_EARLY=0
if [ "$N_BG" -gt 0 ]; then
  BG_TS="$(grep -a -m1 'App backgrounded' "$FILE" | awk '{print $2}')"
  BG_D=$(( ( $(tosec "$BG_TS") - $(tosec "$LAUNCH_TS") + 86400 ) % 86400 ))
  if [ "$BG_D" -le 5 ]; then BG_EARLY=1; BG_NOTE="YES (${BG_D}s after launch)"; else BG_NOTE="no (${BG_D}s after launch)"; fi
fi

REASONS=""
[ "$N_DOFF" -gt 0 ] && REASONS="$REASONS doffed;"
[ "$N_OFF" -gt 0 ] && REASONS="$REASONS screen-OFF;"
[ "$BG_EARLY" = 1 ] && REASONS="$REASONS backgrounded<=5s;"
[ "$N_PAUSE" -gt 0 ] && REASONS="$REASONS unity-pause-timeout;"
[ "$HEADSET" = worn ] && [ "$N_ON" -eq 0 ] && REASONS="$REASONS worn-but-no-screen-ON;"
[ -n "$P" ] || REASONS="$REASONS no-game-pid;"
[ -s "$FILE" ] || REASONS="$REASONS empty-log;"
if [ -z "$REASONS" ]; then VERDICT=VALID; else VERDICT="INVALID ($REASONS)"; fi

ALIVE="no"
[ -n "$P" ] && case " $END_PIDS " in *" $P "*) ALIVE="yes" ;; esac

WIPED=0
[ "$INSTALL_BEFORE" = "$INSTALL_AFTER" ] || WIPED=1

echo "== quest_run $NAME =="
echo "log:        $LOG$([ "$FILE" = "$DUMP" ] && echo "  (capture died early; analysed $DUMP)")"
echo "timestamps: first ${FIRST_TS:-none}  last ${LAST_FULL:-none}  (launch $LAUNCH_TS, end $END_TS device time)"
echo "game pid:   ${P:-none}  alive at end: $ALIVE  (pidof at end: [${END_PIDS}])"
echo "install:    before: $INSTALL_BEFORE"
echo "            after:  ${INSTALL_AFTER:-none}"
[ "$WIPED" = 1 ] && echo "WARNING DATA WIPED: firstInstallTime changed"
echo "validity:   doffed=$N_DOFF  screen OFF=$N_OFF  screen ON=$N_ON  App backgrounded=$N_BG (within 5s of launch: $BG_NOTE)  pause the Unity Engine=$N_PAUSE"
echo "            headset=$HEADSET  verdict: $VERDICT"
echo "crashes:    FATAL=$(pcnt 'FATAL')  SIGSEGV=$(sigcnt 'SIGSEGV')  SIGSYS=$(sigcnt 'SIGSYS')  JNI DETECTED ERROR=$(pcnt 'JNI DETECTED ERROR')"
echo "            tombstone=$(cnt 'tombstone')  F DEBUG=$(cnt ' F DEBUG')  (last two: all pids)"
echo "cleanup:    $CLEANUP_NOTE"
if [ -n "$GREP_RE" ]; then
  TOTAL="$(awk -v pid="$P" '$3 == pid' "$FILE" | grep -a -c -E -e "$GREP_RE" || true)"
  echo "grep '$GREP_RE' (game pid): $TOTAL matching lines, showing up to 80"
  awk -v pid="$P" '$3 == pid' "$FILE" | grep -a -E -e "$GREP_RE" | head -n 80 || true
fi

SUMMARY_DONE=1
if [ "$WIPED" = 1 ]; then RC=3
elif [ "$VERDICT" != VALID ]; then RC=2
else RC=0; fi
exit "$RC"
