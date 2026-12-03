#!/usr/bin/env bash
#
# deploy-test.sh — full EthBridge dev loop (mirrors the `agy` runner loop).
#
#   rsync repo        -> runner
#   native build      -> on runner (-Wall -Wextra -Werror, 16 KB 0x4000 LOAD align)
#   assembleDebug     -> on runner
#   pull APK          -> local
#   install           -> Pixel (debug re-install, same signature)
#   link bounce       -> laptop enp2s0f0 via NetworkManager
#   smoke checks      -> gateway ping v4+v6, DNS lookups, IPv4/IPv6 egress
#   speedtest suite   -> HTTP :5201 DL/UL (v4+v6) + raw TCP :5202/:5203
#
# Usage:
#   scripts/deploy-test.sh [--no-bounce] [--no-speedtest] [--skip-build]
#
# Options:
#   --skip-build     Skip rsync + runner build; use the locally available APK.
#   --no-bounce      Do not bounce the laptop bridge link.
#   --no-speedtest   Do not run the speedtest suite.
#
# Env overrides (defaults shown):
#   RUNNER_HOST=ubuntu@3.227.117.91
#   RUNNER_PROJ=~/projects/ethbridge
#   DEVICE=192.168.0.166:40053
#   BRIDGE_IF=enp2s0f0
#   NM_CONN=ethbridge-test
#   APK=app/build/outputs/apk/debug/app-debug.apk
set -euo pipefail

# ---- config ---------------------------------------------------------------
RUNNER_HOST="${RUNNER_HOST:-ubuntu@3.227.117.91}"
RUNNER_PROJ="${RUNNER_PROJ:-~/projects/ethbridge}"
DEVICE="${DEVICE:-192.168.0.166:40053}"
BRIDGE_IF="${BRIDGE_IF:-enp2s0f0}"
NM_CONN="${NM_CONN:-ethbridge-test}"
APK="${APK:-app/build/outputs/apk/debug/app-debug.apk}"

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

DO_BOUNCE=1
DO_SPEEDTEST=1
DO_BUILD=1
for arg in "$@"; do
  case "$arg" in
    --skip-build)  DO_BUILD=0 ;;
    --no-bounce)   DO_BOUNCE=0 ;;
    --no-speedtest) DO_SPEEDTEST=0 ;;
    *) echo "Unknown option: $arg" >&2; exit 2 ;;
  esac
done

step() { printf '\n\033[1;36m== %s ==\033[0m\n' "$*"; }
ok()   { printf '\033[1;32m  OK: %s\033[0m\n' "$*"; }
die()  { printf '\033[1;31mFAIL: %s\033[0m\n' "$*" >&2; exit 1; }

adb() { command adb -s "$DEVICE" "$@"; }

# ---- 1. sync repo to runner ----------------------------------------------
if [[ "$DO_BUILD" == 1 ]]; then
  step "1/7 rsync -> ${RUNNER_HOST}"
  rsync -az --delete \
    --exclude '.git' --exclude '.gradle' --exclude 'build' \
    --exclude 'app/build' --exclude 'local.properties' \
    --exclude '*.apk' --exclude '*.aab' --exclude '*.so' \
    --exclude 'native/tunnel/obj' --exclude 'native/tunnel/libs' \
    --exclude '.idea' \
    -e ssh \
    "$ROOT_DIR"/ "${RUNNER_HOST}:${RUNNER_PROJ}/"
  ok "synced"

  # ---- 2. native build on runner ------------------------------------------
  step "2/7 native build on runner (-Wall -Wextra -Werror, 16 KB align)"
  ssh "$RUNNER_HOST" "bash -s" <<'REMOTE'
set -euo pipefail
cd ~/projects/ethbridge
SDK="${ANDROID_HOME:-$HOME/android-sdk}"
NDK_BIN="$(ls -d "${SDK}"/ndk/*/ndk-build 2>/dev/null | sort -V | tail -n1)"
[ -x "$NDK_BIN" ] || { echo "ndk-build not found" >&2; exit 1; }
echo "ndk: $NDK_BIN"
"$NDK_BIN" \
  NDK_PROJECT_PATH=native/tunnel \
  APP_BUILD_SCRIPT=native/tunnel/Android.mk \
  NDK_APPLICATION_MK=native/tunnel/Application.mk \
  APP_ABI=arm64-v8a \
  -j"$(nproc)" >/tmp/ndk.log 2>&1 || { tail -30 /tmp/ndk.log >&2; exit 1; }
SO=native/tunnel/libs/arm64-v8a/libethbridge.so
[ -f "$SO" ] || { echo "missing $SO" >&2; exit 1; }
# 16 KB page alignment gate
BAD="$(readelf -l -W "$SO" | awk '$1=="LOAD" && $NF!="0x4000" { print $0 }')"
[ -z "$BAD" ] || { echo "non-0x4000 LOAD:" >&2; echo "$BAD" >&2; exit 1; }
mkdir -p app/src/main/jniLibs/arm64-v8a
cp "$SO" app/src/main/jniLibs/arm64-v8a/libethbridge.so
echo "native OK: $(stat -c%s "$SO") bytes, 0x4000 LOAD aligned"
REMOTE
  ok "native built"

  # ---- 3. assembleDebug on runner ------------------------------------------
  step "3/7 assembleDebug on runner"
  ssh "$RUNNER_HOST" "JAVA_HOME=/usr/lib/jvm/java-21-openjdk-amd64 PATH=/usr/lib/jvm/java-21-openjdk-amd64/bin:\$PATH bash -s" <<'REMOTE'
set -euo pipefail
cd ~/projects/ethbridge
./gradlew --no-daemon assembleDebug >/tmp/gradle.log 2>&1 || { tail -40 /tmp/gradle.log >&2; exit 1; }
ls -la app/build/outputs/apk/debug/app-debug.apk | awk '{print $5, $9}'
REMOTE
  ok "assembleDebug done"

  # ---- 4. pull APK -----------------------------------------------------------
  step "4/7 pull APK"
  scp -q "${RUNNER_HOST}:${RUNNER_PROJ%/}/app/build/outputs/apk/debug/app-debug.apk" "$ROOT_DIR/$APK"
  sha256sum "$ROOT_DIR/$APK" | awk '{print "  sha256: " $1}'
  ok "pulled $APK"
else
  step "1-4/7 build skipped (--skip-build)"
  [ -f "$ROOT_DIR/$APK" ] || die "no local APK at $APK"
fi

# ---- 5. install to Pixel -----------------------------------------------------
step "5/7 install -> $DEVICE"
adb shell input keyevent KEYCODE_WAKEUP >/dev/null 2>&1 || true
if adb install -r "$ROOT_DIR/$APK" >/dev/null 2>&1; then
  ok "installed (re-install)"
else
  # Signature mismatch (e.g. release key currently installed): uninstall first.
  echo "  re-install failed (likely signature change) -> uninstall + clean install"
  adb uninstall ngo.xnet.ethbridge >/dev/null 2>&1 || true
  adb install "$ROOT_DIR/$APK" || die "install failed (is device online?)"
  ok "installed (clean)"
fi
adb shell pm path ngo.xnet.ethbridge >/dev/null
ok "installed $(adb shell dumpsys package ngo.xnet.ethbridge | grep versionName | head -1 | tr -d '\r')"

# restart the app so the service rebinds the USB device
adb shell am force-stop ngo.xnet.ethbridge >/dev/null 2>&1 || true
adb shell am start -n ngo.xnet.ethbridge/.MainActivity --ez autostart true >/dev/null
sleep 4
SVC="$(adb shell dumpsys activity services ngo.xnet.ethbridge/.EthTetherService | grep -c ServiceRecord || true)"
[[ "$SVC" -ge 1 ]] || echo "  WARN: EthTetherService not visible yet (USB perm dialog may be up)"
ok "app launched"

# ---- 6. link bounce + smoke checks -------------------------------------------
if [[ "$DO_BOUNCE" == 1 ]]; then
  step "6/7 link bounce ($NM_CONN)"
  nmcli connection down "$NM_CONN" >/dev/null
  sleep 1
  nmcli connection up "$NM_CONN" >/dev/null
  sleep 4
  ok "bounced"
fi

step "6b/7 smoke checks via $BRIDGE_IF"
ip -4 -o addr show dev "$BRIDGE_IF" | awk '{print "  v4: " $4}'
ip -6 -o addr show dev "$BRIDGE_IF" | awk '$4 !~ /^fe80/ {print "  v6: " $4}'
ping -c 2 -W 2 -I "$BRIDGE_IF" 10.200.0.1 >/dev/null 2>&1 && ok "ping v4 gateway" || die "ping v4 gateway failed"
ping6 -c 2 -W 2 -I "$BRIDGE_IF" fd00:c800::1 >/dev/null 2>&1 && ok "ping6 gateway" || die "ping6 gateway failed"

# DNS checks (should all succeed: 8/8)
DNS_OK=0; DNS_TOTAL=8
for h in google.com github.com cloudflare.com openai.com example.com wikipedia.org kernel.org android.com; do
  if getent ahostsv4 "$h" >/dev/null 2>&1; then DNS_OK=$((DNS_OK+1)); fi
done
echo "  dns: ${DNS_OK}/${DNS_TOTAL} resolved"
[[ "$DNS_OK" == "$DNS_TOTAL" ]] || echo "  WARN: dns resolution incomplete"

V4="$(curl -4 --interface "$BRIDGE_IF" -s --max-time 6 https://api.ipify.org 2>/dev/null || true)"
V6="$(curl -6 --interface "$BRIDGE_IF" -s --max-time 6 https://api6.ipify.org 2>/dev/null || true)"
[ -n "$V4" ] && ok "egress IPv4: $V4" || die "egress IPv4 failed"
[ -n "$V6" ] && ok "egress IPv6: $V6" || echo "  WARN: egress IPv6 failed"

# ---- 7. speedtest suite --------------------------------------------------------
if [[ "$DO_SPEEDTEST" == 1 ]]; then
  step "7/7 speedtest suite via :5201/:5202/:5203"
  http_dl() { # $1=url
    local out
    out="$(curl -s -o /dev/null -w '%{size_download} %{time_total}' "$1" 2>/dev/null || true)"
    [ -n "$out" ] && awk -v o="$out" 'BEGIN{split(o,a," "); if (a[1]>0) printf "  %-44s %8.2f Mbps\n", "'"$1"'", (a[1]*8/a[2])/1e6}'
  }
  http_ul() { # $1=url
    local out
    out="$(dd if=/dev/zero bs=1M count=50 2>/dev/null | curl -s -o /dev/null -w '%{size_upload} %{time_total}' -T - "$1" 2>/dev/null || true)"
    [ -n "$out" ] && awk -v o="$out" 'BEGIN{split(o,a," "); if (a[1]>0) printf "  %-44s %8.2f Mbps\n", "'"$1"'", (a[1]*8/a[2])/1e6}'
  }
  http_dl "http://10.200.0.1:5201/down?bytes=50000000"
  http_ul "http://10.200.0.1:5201/up"
  http_dl "http://[fd00:c800::1]:5201/down?bytes=50000000"
  http_dl "http://10.200.0.1:5201/down?bytes=200000000"
  raw_dl() {
    timeout 10 nc "$1" 5202 >/dev/null 2>&1 && echo "  raw-tcp :5202 DL  (${1}) ok" || echo "  raw-tcp :5202 DL  (${1}) unavailable"
  }
  raw_dl 10.200.0.1
  raw_dl fd00:c800::1
  ok "suite done (see rates above)"
fi

printf '\n\033[1;32mdev loop complete ✔\033[0m\n'