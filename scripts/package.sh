#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# One-command macOS packaging entrypoint for OnePlus Pad 2 Pro (erhai / OPD2413, SM8750) -> iPadOS 27.0.1 (24A446, 4K).
set -euo pipefail

DEVICE_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
UNIXNU_DIR="${UNIXNU_DIR:-${DEVICE_DIR}/../UniXNU}"
UEFI_DIR="${UEFI_DIR:-${DEVICE_DIR}/../uefi-sheng}"
OS_PROFILE="ipados-27.0.1-24A446"
PAGE_SIZE="4k"
RAM_SKU="16gb"
GPU_BACKEND="native"
DEFCONFIG="erhai_ipados27_defconfig"
BRINGUP=0
IPSW_PATH=""
UNIQUE_CHIP_ID="${UNIXNU_UNIQUE_CHIP_ID:-}"
DRY_RUN=0

usage() {
  cat << 'EOF'
Usage: scripts/package.sh [options]

Build native iPadOS 27.0.1 (24A446, arm64e, 4 KiB pages) boot image for the split storage layout
for OnePlus Pad 2 Pro (erhai / OPD2413, SM8750 / Adreno 830).

Options:
  --os 27                  OS profile (default: ipados-27.0.1-24A446)
  --page-size 4k           CPU page size (SM8750 Oryon requires 4k; 16k is rejected)
  --ram 12gb|16gb          RAM SKU label (default: 16gb; UEFI reads live ABL FDT)
  --gpu-backend native|m2v Metal backend (default: native -> NativeMetal-A830 a830-direct)
  --bringup                Use safe first-boot CPU-framebuffer defconfig (no GPU handoff)
  --unixnu PATH            Path to UniXNU core checkout (default: ../UniXNU)
  --uefi PATH              Path to uefi-sheng checkout (default: ../uefi-sheng)
  --ipsw PATH              Optional local iPadOS 27.0.1 (24A446) IPSW file
  --unique-chip-id HEX     Private 64-bit platform seed (or env UNIXNU_UNIQUE_CHIP_ID)
  --dry-run                Verify configuration, Format-2 resolution, and print build plan
  -h, --help               Show this help
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --os)
      case "${2:-}" in
        27|ipados-27|ipados-27.0.1-24A446) OS_PROFILE="ipados-27.0.1-24A446" ;;
        *) echo "[ERROR] Unsupported --os value: ${2:-} (only 27 / ipados-27.0.1-24A446 supported)" >&2; exit 2 ;;
      esac
      shift 2 ;;
    --page-size)
      PAGE_SIZE="${2:-}"
      if [[ "$PAGE_SIZE" != "4k" ]]; then
        echo "[ERROR] SM8750 Oryon cores do not implement 16 KiB pages (TGran16); --page-size must be 4k" >&2
        exit 2
      fi
      shift 2 ;;
    --ram)
      RAM_SKU="${2:-}"
      shift 2 ;;
    --gpu-backend)
      GPU_BACKEND="${2:-}"
      if [[ "$GPU_BACKEND" != "native" && "$GPU_BACKEND" != "m2v" ]]; then
        echo "[ERROR] --gpu-backend must be 'native' or 'm2v'" >&2
        exit 2
      fi
      shift 2 ;;
    --bringup)
      DEFCONFIG="erhai_ipados27_bringup_defconfig"
      BRINGUP=1
      shift ;;
    --init-data)
      echo "[ERROR] Data initialization is disabled in this profile." >&2
      exit 2 ;;
    --unixnu)
      UNIXNU_DIR="$2"; shift 2 ;;
    --uefi)
      UEFI_DIR="$2"; shift 2 ;;
    --ipsw)
      IPSW_PATH="$2"; shift 2 ;;
    --unique-chip-id)
      UNIQUE_CHIP_ID="$2"; shift 2 ;;
    --dry-run)
      DRY_RUN=1; shift ;;
    -h|--help)
      usage; exit 0 ;;
    *)
      echo "[ERROR] Unknown option: $1" >&2; usage; exit 2 ;;
  esac
done

UNIXNU_DIR="$(cd "$UNIXNU_DIR" 2>/dev/null && pwd || echo "$UNIXNU_DIR")"
if [[ ! -x "${UNIXNU_DIR}/unixnu" ]]; then
  echo "[ERROR] UniXNU checkout not found at ${UNIXNU_DIR} (pass --unixnu PATH)" >&2
  exit 1
fi

echo "==> [1/5] Running erhai preflight verification"
python3 "${DEVICE_DIR}/scripts/check-erhai.py" --unixnu "${UNIXNU_DIR}"

echo "==> [2/5] Selecting Format-2 defconfig (${DEFCONFIG})"
# Omit --os for the board's native profile so UniXNU preserves the selected bringup defconfig in state.json.
"${UNIXNU_DIR}/unixnu" defconfig "${DEFCONFIG}" -D "${DEVICE_DIR}"

echo "==> [3/5] Resolving status"
"${UNIXNU_DIR}/unixnu" status --json -D "${DEVICE_DIR}" > /dev/null
echo "    Format-2 status OK (board=erhai, soc=SM8750, os=${OS_PROFILE}, defconfig=${DEFCONFIG}, page_size=4096, ram=${RAM_SKU}, gpu=${GPU_BACKEND})"

if [[ "$DRY_RUN" -eq 1 ]]; then
  echo "==> [4/5] Dry-run validation of UEFI patch, Adreno 830 kernel inputs, display ABI, and NativeMetal-A830"
  python3 "${DEVICE_DIR}/scripts/prepare-erhai-uefi.py" --check
  python3 "${DEVICE_DIR}/scripts/build-erhai-adreno830.py" --check-inputs
  python3 "${DEVICE_DIR}/scripts/build-erhai-display-27.py" --check-inputs
  python3 "${DEVICE_DIR}/scripts/build-native-metal-a830-ios27.py" --unixnu "${UNIXNU_DIR}" --dry-run
  echo "==> [5/5] Dry-run complete! No boot image or device partition was written."
  exit 0
fi

if [[ "$(uname -s)" != "Darwin" ]]; then
  echo "[ERROR] Full kernel/prelink/IPSW packaging requires macOS (Xcode + iPhoneOS SDK + /usr/bin/aea)." >&2
  echo "        Run with --dry-run on Linux to validate configuration and inputs." >&2
  exit 1
fi

if [[ -z "$UNIQUE_CHIP_ID" ]]; then
  echo "[ERROR] Provide a private 64-bit platform seed via --unique-chip-id HEX or UNIXNU_UNIQUE_CHIP_ID" >&2
  exit 2
fi

echo "==> [4/5] Preparing erhai UEFI checkout (${UEFI_DIR})"
python3 "${DEVICE_DIR}/scripts/prepare-erhai-uefi.py" --uefi "${UEFI_DIR}"

echo "==> [5/5] Invoking UniXNU package pipeline"
export UNIXNU_PAGE_SIZE=4096
export UNIXNU_GPU_BACKEND="${GPU_BACKEND}"
export UNIXNU_UNIQUE_CHIP_ID="${UNIQUE_CHIP_ID}"
export ERHAI_RAM_SKU="${RAM_SKU}"

BUILD_ARGS=()
if [[ "$BRINGUP" -eq 1 ]]; then
  export ERHAI_GPU_STUB_ONLY=1
  BUILD_ARGS+=(
    --kernel-arg sm8750-gpu=0
    --kernel-arg gpu-metal=0
    --kernel-arg a830-direct=0
    --kernel-arg fb-gpu=0
    --kernel-arg dpu-scanout=0
  )
else
  export ERHAI_GPU_STUB_ONLY=0
  BUILD_ARGS+=(--kernel-arg dpu-scanout=0)  # Keep firmware GOP for early display.
fi
if [[ -n "$IPSW_PATH" ]]; then
  BUILD_ARGS+=(--ipsw "$IPSW_PATH")
fi

"${UNIXNU_DIR}/unixnu" fetch -D "${DEVICE_DIR}"
"${UNIXNU_DIR}/unixnu" build firmware -D "${DEVICE_DIR}" --uefi "${UEFI_DIR}"
python3 "${DEVICE_DIR}/scripts/erhai_unixnu.py" "${UNIXNU_DIR}" build kernel prelink payload \
  -D "${DEVICE_DIR}" --uefi "${UEFI_DIR}" "${BUILD_ARGS[@]}"
"${UNIXNU_DIR}/unixnu" bootimg -D "${DEVICE_DIR}" --uefi "${UEFI_DIR}" --dtb "${DEVICE_DIR}/build/erhai/erhai.dtb"
