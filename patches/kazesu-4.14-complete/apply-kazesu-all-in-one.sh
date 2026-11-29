#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
# ==============================================================================
# KazeSU v1.0.1+ / Native 4.14 KPM / SUSFS v2.4.0 / Hideapps SU /
# True Stock SELinux Hide (+ adbroot Sanitization) / KazeMount
# Universal All-in-One Kernel Patch Installer for Linux 4.14 ARM64 Kernels
# ==============================================================================
#
# Usage:
#   bash apply-kazesu-all-in-one.sh <kernel_source_dir> [options]
#
# Options:
#   --defconfig <path>   Defconfig to update (relative to kernel_dir or absolute)
#   --dry-run            Check patches & wiring without modifying any files
#   --reverse            Revert applied kernel patches cleanly
#   --verify-only        Only run post-apply verification audit on kernel_dir
#   --kernel-only        Patch kernel tree only (skip cloning/patching KernelSU/)
#   --upstream-ksu       Clone upstream KazeSU (72fe2308) + apply 06-kazesu-driver-4.14.patch
#                        instead of cloning FinalEditing/KazeSU@main-2026-11-28
#   --force-standalone   Overwrite fs/susfs.c, include/linux/susfs*.h, fs/nomount/
#                        from standalone/ even if they already exist
#   -h, --help           Show this help
# ==============================================================================

set -euo pipefail

SUITE_DIR="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
MOD_DIR="${SUITE_DIR}/modules"
STANDALONE_DIR="${SUITE_DIR}/standalone"
KAZESU_FORK_URL="${KAZESU_FORK_URL:-https://github.com/FinalEditing/KazeSU.git}"
KAZESU_FORK_BRANCH="${KAZESU_FORK_BRANCH:-main-2026-11-28}"
KAZESU_UPSTREAM_URL="${KAZESU_UPSTREAM_URL:-https://github.com/KazeSU/KazeSU.git}"
KAZESU_UPSTREAM_REF="${KAZESU_UPSTREAM_REF:-72fe2308bc20fbb1d3a73c80873f35b604d57e32}"

# Colors (disabled if stdout is not a tty)
if [ -t 1 ]; then
    C_RED='\033[0;31m'; C_GRN='\033[0;32m'; C_YLW='\033[1;33m'
    C_BLU='\033[0;34m'; C_CYN='\033[0;36m'; C_RST='\033[0m'
else
    C_RED=''; C_GRN=''; C_YLW=''; C_BLU=''; C_CYN=''; C_RST=''
fi

info() { printf "${C_BLU}[INFO]${C_RST} %s\n" "$*"; }
ok()   { printf "${C_GRN}[ OK ]${C_RST} %s\n" "$*"; }
warn() { printf "${C_YLW}[WARN]${C_RST} %s\n" "$*"; }
err()  { printf "${C_RED}[FAIL]${C_RST} %s\n" "$*" >&2; }

usage() {
    sed -n '2,25p' "$0" | sed 's/^# \{0,1\}//'
    exit 0
}

KERNEL_DIR=""
DEFCONFIG=""
DRY_RUN=0
REVERSE=0
VERIFY_ONLY=0
KERNEL_ONLY=0
UPSTREAM_KSU=0
FORCE_STANDALONE=0

while [ $# -gt 0 ]; do
    case "$1" in
        --defconfig)        DEFCONFIG="$2"; shift 2 ;;
        --defconfig=*)      DEFCONFIG="${1#*=}"; shift ;;
        --dry-run)          DRY_RUN=1; shift ;;
        --reverse)          REVERSE=1; shift ;;
        --verify-only)      VERIFY_ONLY=1; shift ;;
        --kernel-only)      KERNEL_ONLY=1; shift ;;
        --upstream-ksu)     UPSTREAM_KSU=1; shift ;;
        --force-standalone) FORCE_STANDALONE=1; shift ;;
        -h|--help)          usage ;;
        -*)                 err "Unknown option: $1"; exit 1 ;;
        *)
            if [ -z "$KERNEL_DIR" ]; then
                KERNEL_DIR="$1"
            elif [ -z "$DEFCONFIG" ]; then
                DEFCONFIG="$1"
            else
                err "Unexpected positional argument: $1"; exit 1
            fi
            shift
            ;;
    esac
done

if [ -z "$KERNEL_DIR" ]; then
    usage
fi

KERNEL_DIR="$(cd "$KERNEL_DIR" && pwd)"
if [ ! -f "${KERNEL_DIR}/Makefile" ]; then
    err "${KERNEL_DIR} does not look like a Linux kernel source directory (missing Makefile)."
    exit 1
fi

KVER_MAJOR=$(awk -F' = ' '/^VERSION =/{print $2; exit}' "${KERNEL_DIR}/Makefile")
KVER_PATCH=$(awk -F' = ' '/^PATCHLEVEL =/{print $2; exit}' "${KERNEL_DIR}/Makefile")
KVER_SUB=$(awk -F' = ' '/^SUBLEVEL =/{print $2; exit}' "${KERNEL_DIR}/Makefile")
IS_GIT=0
git -C "${KERNEL_DIR}" rev-parse --is-inside-work-tree >/dev/null 2>&1 && IS_GIT=1

printf "${C_CYN}======================================================================${C_RST}\n"
printf "${C_CYN} KazeSU 4.14 Complete Suite (KPM + SUSFS v2.4.0 + Hideapps + SELinux)${C_RST}\n"
printf "${C_CYN}======================================================================${C_RST}\n"
info "Target kernel : ${KERNEL_DIR} (Linux ${KVER_MAJOR}.${KVER_PATCH}.${KVER_SUB})"
[ -n "$DEFCONFIG" ] && info "Target config : ${DEFCONFIG}"
[ "$DRY_RUN" -eq 1 ] && warn "DRY-RUN mode enabled — no files will be modified."

# ------------------------------------------------------------------------------
# Verification audit helper
# ------------------------------------------------------------------------------
verify_tree() {
    local fail=0
    local checks=(
        "fs/exec.c|ksu_handle_execveat"
        "fs/open.c|ksu_handle_faccessat"
        "fs/stat.c|ksu_handle_stat"
        "fs/stat.c|ksu_handle_vfs_fstat"
        "fs/read_write.c|ksu_handle_sys_read"
        "kernel/sys.c|ksu_handle_setresuid"
        "kernel/reboot.c|ksu_handle_sys_reboot"
        "drivers/input/input.c|ksu_handle_input_handle_event"
        "kernel/ptrace.c|child->ptrace_message = 0"
        "include/linux/ksu_hideapps.h|ksu_hideapps_is_current_hidden"
        "fs/proc/base.c|KSU_HIDEAPP_FLAG_PROC_UID_HIDE"
        "fs/proc/cmdline.c|KSU_HIDEAPP_FLAG_CMDLINE_SANITIZE"
        "fs/susfs.c|KSU_HIDEAPP_FLAG_VFS_AUTO_HIDE"
        "security/selinux/ss/hashtab.c|hashtab_unlink"
        "security/selinux/ss/services.c|selinux_ksu_capture_stock_state"
        "security/selinux/ss/services.c|selinux_ksu_sanitize_stock_types"
        "security/selinux/selinuxfs.c|ksu_selinux_hide_get_effective_state"
        "kernel/kallsyms.c|susfs_starts_with(iter->name, \"kpm_\")"
        "fs/nomount/nomount.c|nomount_init"
        "drivers/Makefile|kernelsu"
        "drivers/Kconfig|drivers/kernelsu/Kconfig"
        "Makefile|drivers: security"
    )

    info "Running post-apply kernel verification audit..."
    for entry in "${checks[@]}"; do
        local f="${entry%%|*}"
        local pat="${entry#*|}"
        if [ -f "${KERNEL_DIR}/${f}" ] && grep -qF "$pat" "${KERNEL_DIR}/${f}"; then
            ok "  ${f} -> ${pat}"
        else
            err "  MISSING in ${f}: ${pat}"
            fail=1
        fi
    done

    if [ "$KERNEL_ONLY" -eq 0 ]; then
        for f in \
            "drivers/kernelsu/Kbuild" \
            "drivers/kernelsu/extension/kpm/kpm_loader.c" \
            "drivers/kernelsu/extension/kpm/kpm_hook.c" \
            "drivers/kernelsu/extension/kpm/kpm_transit.S" \
            "drivers/kernelsu/extension/kpm/kp_compat.c"; do
            if [ -e "${KERNEL_DIR}/${f}" ]; then
                ok "  ${f} present"
            else
                err "  MISSING KazeSU/KPM file: ${f}"
                fail=1
            fi
        done
    fi

    if [ -n "$DEFCONFIG" ]; then
        local cfg="$DEFCONFIG"
        [ ! -f "$cfg" ] && cfg="${KERNEL_DIR}/${DEFCONFIG}"
        if [ -f "$cfg" ]; then
            for sym in CONFIG_KSU CONFIG_KSU_MANUAL_HOOK CONFIG_KPM CONFIG_KSU_SUSFS CONFIG_NOMOUNT; do
                if grep -qx "${sym}=y" "$cfg"; then
                    ok "  defconfig: ${sym}=y"
                else
                    err "  defconfig missing: ${sym}=y"
                    fail=1
                fi
            done
        fi
    fi

    if [ "$fail" -eq 0 ]; then
        ok "ALL VERIFICATION CHECKS PASSED!"
    else
        warn "Some checks reported missing items (see [FAIL] lines above)."
    fi
    return "$fail"
}

if [ "$VERIFY_ONLY" -eq 1 ]; then
    verify_tree
    exit $?
fi

# ------------------------------------------------------------------------------
# Smart patch application helper (Idempotent + Exact -> 3way/Fuzz fallback)
# ------------------------------------------------------------------------------
apply_one_patch() {
    local pfile="$1"
    local label="$2"

    if [ ! -s "$pfile" ]; then
        warn "Empty patch skipped: ${label}"
        return 0
    fi

    if [ "$REVERSE" -eq 1 ]; then
        if [ "$IS_GIT" -eq 1 ]; then
            if git -C "$KERNEL_DIR" apply --reverse --check "$pfile" 2>/dev/null; then
                if [ "$DRY_RUN" -eq 1 ]; then
                    ok "[DRY-RUN] Would revert ${label}"
                else
                    git -C "$KERNEL_DIR" apply --reverse "$pfile"
                    ok "Reverted ${label}"
                fi
                return 0
            fi
        elif patch -d "$KERNEL_DIR" -p1 -R -f --dry-run --silent < "$pfile" >/dev/null 2>&1; then
            if [ "$DRY_RUN" -eq 1 ]; then
                ok "[DRY-RUN] Would revert ${label}"
            else
                patch -d "$KERNEL_DIR" -p1 -R -f --silent < "$pfile"
                ok "Reverted ${label}"
            fi
            return 0
        fi
        warn "Not currently applied (or partially modified): ${label}"
        return 0
    fi

    # Already applied check (strict, non-flipping idempotency check)
    if [ "$IS_GIT" -eq 1 ]; then
        if git -C "$KERNEL_DIR" apply --reverse --check "$pfile" 2>/dev/null; then
            ok "Already applied: ${label}"
            return 0
        fi
    else
        if patch -d "$KERNEL_DIR" -p1 -R -f --dry-run --silent < "$pfile" >/dev/null 2>&1; then
            ok "Already applied: ${label}"
            return 0
        fi
    fi

    # Tier 1: Exact clean apply
    if [ "$IS_GIT" -eq 1 ] && git -C "$KERNEL_DIR" apply --check "$pfile" 2>/dev/null; then
        if [ "$DRY_RUN" -eq 1 ]; then
            ok "[DRY-RUN] Clean exact apply: ${label}"
        else
            git -C "$KERNEL_DIR" apply "$pfile"
            ok "Applied cleanly (exact): ${label}"
        fi
        return 0
    elif patch -d "$KERNEL_DIR" -p1 -N -f --dry-run --silent < "$pfile" >/dev/null 2>&1; then
        if [ "$DRY_RUN" -eq 1 ]; then
            ok "[DRY-RUN] Clean patch apply: ${label}"
        else
            patch -d "$KERNEL_DIR" -p1 -N -f --silent < "$pfile"
            ok "Applied cleanly (patch): ${label}"
        fi
        return 0
    fi

    # Tier 2: Fuzzy / 3-way fallback for different 4.14 vendor trees
    warn "Exact context drift on ${label}; trying fuzzy/3-way apply..."
    if [ "$DRY_RUN" -eq 1 ]; then
        if patch -d "$KERNEL_DIR" -p1 -N -f --fuzz=3 --dry-run < "$pfile" >/dev/null 2>&1; then
            ok "[DRY-RUN] Clean fuzzy apply (fuzz=3): ${label}"
            return 0
        fi
        warn "[DRY-RUN] Some hunks in ${label} have context drift on this tree (will need manual conflict merge)."
        return 1
    fi

    if patch -d "$KERNEL_DIR" -p1 -N -f --fuzz=3 --dry-run --silent < "$pfile" >/dev/null 2>&1; then
        patch -d "$KERNEL_DIR" -p1 -N -f --fuzz=3 --silent < "$pfile"
        ok "Applied cleanly with fuzz=3: ${label}"
        return 0
    elif [ "$IS_GIT" -eq 1 ] && git -C "$KERNEL_DIR" apply --3way "$pfile" 2>/dev/null; then
        ok "Applied via git 3-way merge: ${label}"
        return 0
    else
        patch -d "$KERNEL_DIR" -p1 -N -f --fuzz=3 --no-backup-if-mismatch < "$pfile" || true
        warn "Partial apply on ${label} — check any *.rej files in ${KERNEL_DIR} for manual merge."
        return 1
    fi
}

# ------------------------------------------------------------------------------
# Step 1: Install standalone SUSFS / NoMount / ksu_hideapps files on fresh trees
# ------------------------------------------------------------------------------
SUSFS_COPIED=0
NOMOUNT_COPIED=0

filter_patch_for_standalone() {
    local src="$1"
    local dst="$2"
    awk -v skip_susfs="$SUSFS_COPIED" -v skip_nomount="$NOMOUNT_COPIED" '
        /^diff --git / {
            skip = 0
            if (skip_susfs == 1 && ($0 ~ / a\/fs\/susfs\.c / || $0 ~ / a\/include\/linux\/susfs/)) skip = 1
            if (skip_nomount == 1 && $0 ~ / a\/fs\/nomount\//) skip = 1
        }
        !skip { print }
    ' "$src" > "$dst"
}

ensure_standalone_subsystems() {
    [ "$REVERSE" -eq 1 ] && return 0

    if [ "$FORCE_STANDALONE" -eq 1 ] || [ ! -f "${KERNEL_DIR}/fs/susfs.c" ]; then
        info "Installing standalone SUSFS v2.4.0 files..."
        if [ "$DRY_RUN" -eq 0 ]; then
            cp "${STANDALONE_DIR}/fs/susfs.c" "${KERNEL_DIR}/fs/susfs.c"
            cp "${STANDALONE_DIR}/include/linux/susfs.h" "${KERNEL_DIR}/include/linux/susfs.h"
            cp "${STANDALONE_DIR}/include/linux/susfs_def.h" "${KERNEL_DIR}/include/linux/susfs_def.h"
            if ! grep -q "susfs.o" "${KERNEL_DIR}/fs/Makefile"; then
                printf '\nobj-$(CONFIG_KSU_SUSFS) += susfs.o\n' >> "${KERNEL_DIR}/fs/Makefile"
            fi
        fi
        ok "Standalone SUSFS v2.4.0 ready"
        SUSFS_COPIED=1
    fi

    if [ "$FORCE_STANDALONE" -eq 1 ] || [ ! -f "${KERNEL_DIR}/fs/nomount/nomount.c" ]; then
        info "Installing standalone NoMount/KazeMount driver..."
        if [ "$DRY_RUN" -eq 0 ]; then
            mkdir -p "${KERNEL_DIR}/fs/nomount"
            cp "${STANDALONE_DIR}/fs/nomount/"* "${KERNEL_DIR}/fs/nomount/"
            if ! grep -q "nomount/" "${KERNEL_DIR}/fs/Makefile"; then
                printf '\nobj-$(CONFIG_NOMOUNT) += nomount/\n' >> "${KERNEL_DIR}/fs/Makefile"
            fi
            if ! grep -q 'fs/nomount/Kconfig' "${KERNEL_DIR}/fs/Kconfig"; then
                sed -i '$i source "fs/nomount/Kconfig"' "${KERNEL_DIR}/fs/Kconfig"
            fi
        fi
        ok "Standalone NoMount/KazeMount ready"
        NOMOUNT_COPIED=1
    fi

    if [ "$SUSFS_COPIED" -eq 0 ] && [ "$NOMOUNT_COPIED" -eq 0 ]; then
        info "Existing SUSFS & NoMount subsystems detected — patching in place."
    fi
}

# ------------------------------------------------------------------------------
# Step 2: Apply modular kernel patches (01..04)
# ------------------------------------------------------------------------------
ensure_standalone_subsystems

PATCH_WARN=0
P_MOD02="${MOD_DIR}/02-hideapps-su-stealth.patch"
P_MOD04="${MOD_DIR}/04-kpm-kallsyms-stealth-and-nomount.patch"
TMP_FILTER_DIR=""
if [ "$REVERSE" -eq 0 ] && { [ "$SUSFS_COPIED" -eq 1 ] || [ "$NOMOUNT_COPIED" -eq 1 ]; }; then
    TMP_FILTER_DIR="$(mktemp -d)"
    trap 'rm -rf "$TMP_FILTER_DIR"' EXIT
    filter_patch_for_standalone "$P_MOD02" "${TMP_FILTER_DIR}/02.patch"
    filter_patch_for_standalone "$P_MOD04" "${TMP_FILTER_DIR}/04.patch"
    P_MOD02="${TMP_FILTER_DIR}/02.patch"
    P_MOD04="${TMP_FILTER_DIR}/04.patch"
fi

apply_one_patch "${MOD_DIR}/01-kazesu-manual-hooks.patch"             "01: KazeSU 4.14 manual hooks + Makefile + ptrace_message" || PATCH_WARN=1
apply_one_patch "${P_MOD02}"                                           "02: Hideapps SU stealth (procfs, cmdline, SUSFS)"       || PATCH_WARN=1
apply_one_patch "${MOD_DIR}/03-selinux-true-stock-and-adbroot.patch"  "03: True Stock selinux_state + adbroot sanitization"    || PATCH_WARN=1
apply_one_patch "${P_MOD04}"                                           "04: KPM kallsyms stealth + KazeMount nomount fix"      || PATCH_WARN=1

# Ensure drivers/Makefile & drivers/Kconfig wire drivers/kernelsu (idempotent)
if [ "$REVERSE" -eq 0 ] && [ "$DRY_RUN" -eq 0 ]; then
    if ! grep -q "kernelsu" "${KERNEL_DIR}/drivers/Makefile"; then
        printf '\nobj-$(CONFIG_KSU) += kernelsu/\n' >> "${KERNEL_DIR}/drivers/Makefile"
        ok "Wired drivers/Makefile -> kernelsu/"
    fi
    if ! grep -q 'drivers/kernelsu/Kconfig' "${KERNEL_DIR}/drivers/Kconfig"; then
        sed -i '/^endmenu/i source "drivers/kernelsu/Kconfig"' "${KERNEL_DIR}/drivers/Kconfig"
        ok "Wired drivers/Kconfig -> drivers/kernelsu/Kconfig"
    fi
fi

# ------------------------------------------------------------------------------
# Step 3: Set up KazeSU + Native 4.14 KPM driver & scripts/kazesu-4.14.patch
# ------------------------------------------------------------------------------
if [ "$REVERSE" -eq 0 ] && [ "$KERNEL_ONLY" -eq 0 ]; then
    info "Configuring KazeSU + Native 4.14 KPM driver..."
    if [ "$DRY_RUN" -eq 1 ]; then
        ok "[DRY-RUN] Would set up KernelSU/, drivers/kernelsu symlink, and scripts/kazesu-4.14.patch"
    else
        mkdir -p "${KERNEL_DIR}/scripts"
        cp "${MOD_DIR}/06-kazesu-driver-4.14.patch" "${KERNEL_DIR}/scripts/kazesu-4.14.patch"

        if [ ! -e "${KERNEL_DIR}/KernelSU/.git" ]; then
            if [ "$UPSTREAM_KSU" -eq 1 ]; then
                git clone --filter=blob:none "$KAZESU_UPSTREAM_URL" "${KERNEL_DIR}/KernelSU"
                git -C "${KERNEL_DIR}/KernelSU" checkout -q "$KAZESU_UPSTREAM_REF"
            else
                git clone --filter=blob:none -b "$KAZESU_FORK_BRANCH" "$KAZESU_FORK_URL" "${KERNEL_DIR}/KernelSU"
            fi
        fi

        # Apply driver patch if KernelSU does not yet have native 4.14 KPM runtime
        if [ ! -f "${KERNEL_DIR}/KernelSU/kernel/extension/kpm/kpm_loader.c" ]; then
            if ! git -C "${KERNEL_DIR}/KernelSU" apply --reverse --check "${KERNEL_DIR}/scripts/kazesu-4.14.patch" 2>/dev/null; then
                git -C "${KERNEL_DIR}/KernelSU" apply --check "${KERNEL_DIR}/scripts/kazesu-4.14.patch"
                git -C "${KERNEL_DIR}/KernelSU" apply "${KERNEL_DIR}/scripts/kazesu-4.14.patch"
                ok "Applied 06-kazesu-driver-4.14.patch onto KernelSU/"
            fi
        else
            ok "KernelSU/ already contains Native 4.14 KPM + Hideapps + SELinux Hide driver"
        fi

        if [ ! -L "${KERNEL_DIR}/drivers/kernelsu" ]; then
            rm -rf "${KERNEL_DIR}/drivers/kernelsu"
            ln -s ../KernelSU/kernel "${KERNEL_DIR}/drivers/kernelsu"
            ok "Created symlink drivers/kernelsu -> ../KernelSU/kernel"
        fi
    fi
fi

# ------------------------------------------------------------------------------
# Step 4: Merge portable Kconfig fragment into target defconfig
# ------------------------------------------------------------------------------
if [ "$REVERSE" -eq 0 ] && [ -n "$DEFCONFIG" ]; then
    CFG_PATH="$DEFCONFIG"
    [ ! -f "$CFG_PATH" ] && CFG_PATH="${KERNEL_DIR}/${DEFCONFIG}"
    if [ ! -f "$CFG_PATH" ]; then
        err "Defconfig not found: ${DEFCONFIG}"
        exit 1
    fi

    info "Merging portable Kconfig fragment into ${CFG_PATH}..."
    if [ "$DRY_RUN" -eq 1 ]; then
        ok "[DRY-RUN] Would merge $(basename "${MOD_DIR}/05-defconfig-kazesu-kpm-susfs.fragment") into ${CFG_PATH}"
    else
        while IFS= read -r line; do
            case "$line" in
                ""|\#*)
                    if [[ "$line" =~ ^#\ (CONFIG_[A-Za-z0-9_]+)\ is\ not\ set$ ]]; then
                        sym="${BASH_REMATCH[1]}"
                        if grep -qE "^(${sym}=|# ${sym} is not set)" "$CFG_PATH"; then
                            sed -i -E "s@^(${sym}=.*|# ${sym} is not set)\$@# ${sym} is not set@" "$CFG_PATH"
                        else
                            printf '%s\n' "$line" >> "$CFG_PATH"
                        fi
                    fi
                    ;;
                CONFIG_*=*)
                    sym="${line%%=*}"
                    if grep -qE "^(${sym}=|# ${sym} is not set)" "$CFG_PATH"; then
                        sed -i -E "s@^(${sym}=.*|# ${sym} is not set)\$@${line}@" "$CFG_PATH"
                    else
                        printf '%s\n' "$line" >> "$CFG_PATH"
                    fi
                    ;;
            esac
        done < "${MOD_DIR}/05-defconfig-kazesu-kpm-susfs.fragment"
        ok "Updated defconfig: ${CFG_PATH}"
    fi
fi

# ------------------------------------------------------------------------------
# Step 5: Final Verification Audit
# ------------------------------------------------------------------------------
if [ "$DRY_RUN" -eq 0 ] && [ "$REVERSE" -eq 0 ]; then
    verify_tree || true
fi

if [ "$PATCH_WARN" -ne 0 ]; then
    warn "Completed with partial/fuzzy hunks — review any *.rej files before compiling."
    exit 2
fi

ok "Done! Kernel tree is ready to build."
