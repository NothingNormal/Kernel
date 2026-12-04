#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
KERNEL_DIR="$(cd "${SCRIPT_DIR}/../../.." && pwd)"
ROM_ROOT="$(cd "${KERNEL_DIR}/../../.." && pwd)"
CLANG="${ROM_ROOT}/prebuilts/clang/host/linux-x86/clang-r547379/bin/clang"
READELF="${ROM_ROOT}/prebuilts/clang/host/linux-x86/clang-r547379/bin/llvm-readelf"
OUT_DIR="${KERNEL_DIR}/KernelSU/dist"

if [[ ! -x "${CLANG}" ]]; then
    echo "error: clang not found at ${CLANG}" >&2
    exit 1
fi

mkdir -p "${OUT_DIR}"

CFLAGS=(
    --target=aarch64-linux-gnu
    -O2
    -Wall
    -Wextra
    -Werror
    -ffreestanding
    -fno-builtin
    -fno-stack-protector
    -fno-asynchronous-unwind-tables
    -fno-unwind-tables
    -fno-PIE
    -fno-PIC
    -fno-common
    -mno-outline-atomics
    -mgeneral-regs-only
    -c
)

build_one() {
    local name="$1"
    local src="${SCRIPT_DIR}/${name}.c"
    local out="${OUT_DIR}/${name}.kpm"

    echo "[KPM] Building ${name}.kpm ..."
    "${CLANG}" "${CFLAGS[@]}" "${src}" -o "${out}"
    cp -f "${out}" "${SCRIPT_DIR}/${name}.kpm"
    echo "[KPM] Built ${out}"
    if [[ -x "${READELF}" ]]; then
        echo "[KPM] Undefined symbols & sections (${name}.kpm):"
        "${READELF}" -S "${out}" | grep -E "\.kpm\.|\.text|\.data|\.rodata|\.bss" || true
        "${READELF}" -r "${out}" | grep -E "R_AARCH64_" | awk '{print $3}' | sort -u
    fi
}

build_one "obsidian_stealth"
build_one "kpm_selftest"
