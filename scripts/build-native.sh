#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
NATIVE_DIR="${ROOT_DIR}/native/tunnel"
OUT_SO="${ROOT_DIR}/app/src/main/jniLibs/arm64-v8a/libethbridge.so"

ANDROID_HOME="${ANDROID_HOME:-$HOME/android-sdk}"
NDK_BIN="${NDK_BIN:-$(ls -d "${ANDROID_HOME}"/ndk/*/ndk-build 2>/dev/null | sort -V | tail -n1 || true)}"

if [[ -z "${NDK_BIN}" || ! -x "${NDK_BIN}" ]]; then
  echo "Error: ndk-build not found. Set NDK_BIN or ANDROID_HOME." >&2
  exit 1
fi

echo "Building libethbridge.so with ${NDK_BIN}..."
"${NDK_BIN}" \
  NDK_PROJECT_PATH="${NATIVE_DIR}" \
  APP_BUILD_SCRIPT="${NATIVE_DIR}/Android.mk" \
  NDK_APPLICATION_MK="${NATIVE_DIR}/Application.mk" \
  APP_ABI=arm64-v8a \
  -j"$(nproc)"

BUILT_SO="${NATIVE_DIR}/libs/arm64-v8a/libethbridge.so"
if [[ ! -f "${BUILT_SO}" ]]; then
  echo "Error: expected output not found at ${BUILT_SO}" >&2
  exit 1
fi

if command -v readelf >/dev/null 2>&1; then
  echo "Checking ELF LOAD segment alignment (Android 16KB page compatibility)..."
  readelf -l "${BUILT_SO}" | grep -E "LOAD|Align" || true
  BAD_ALIGN="$(readelf -l -W "${BUILT_SO}" | awk '$1 == "LOAD" && $NF != "0x4000" { print $0 }')"
  if [[ -n "${BAD_ALIGN}" ]]; then
    echo "Error: LOAD segment(s) not 0x4000 aligned:" >&2
    echo "${BAD_ALIGN}" >&2
    exit 1
  fi
fi

mkdir -p "$(dirname "${OUT_SO}")"
cp -v "${BUILT_SO}" "${OUT_SO}"
echo "Updated ${OUT_SO}"
