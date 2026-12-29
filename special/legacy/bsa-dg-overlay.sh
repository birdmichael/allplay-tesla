#!/bin/sh
# Tesla MCU2 — enable the BSA Data Gateway (RFCOMM/SPP) path that wireless CarPlay
# needs, by shadowing the factory bsa_server seccomp policy at runtime.
#
# WHY THIS IS NEEDED
#   The factory policy /etc/kafel/bsa_server.kafel allows fcntl only for
#   F_GETFD/F_SETFL and does not list `dup`. When bsa_server creates the DG UIPC
#   data socket (to relay RFCOMM bytes to a BSA client) it calls fcntl(fd,F_GETFL)
#   to make that socket non-blocking — which the kernel seccomp filter rejects with
#   EACCES. Result: RFCOMM server channels come up but the DG data relay never does,
#   so no wireless-CarPlay BT handshake. Tesla's own btd never uses BSA_Dg, so the
#   factory never needed F_GETFL/dup. Verified on-car: the two missing syscalls are
#   fcntl(F_GETFL) (72) and dup (32).
#
# HOW THE OVERLAY WORKS (and why it is safe)
#   The rootfs is read-only squashfs, so the file cannot be edited on disk. Instead
#   we bind-mount a patched copy OVER the path. The squashfs blocks are untouched, so
#   dm-verity (which checks blocks, not the VFS view) is NOT tripped. minijail0 reads
#   `-S /etc/kafel/bsa_server.kafel` and compiles kafel->BPF in the HOST mount
#   namespace BEFORE pivot_root, so the bind-mount over that path is honored on the
#   next `sv restart bsa_server`. The file is single-purpose: no other kafel includes
#   it and only bsa_server uses SANDBOX_PROFILE=bsa_server, so nothing else is
#   affected. The overlay is tmpfs-backed (lives under /run) and therefore vanishes on
#   reboot. carplayd runs `apply` itself (--bt-overlay) before it first uses Bluetooth,
#   that is only while the connection mode allows wireless CarPlay.
#
# USAGE
#   sh bsa-dg-overlay.sh apply     # patch + bind-mount + restart bsa_server (does nothing if active)
#   sh bsa-dg-overlay.sh revert    # umount + restart bsa_server (back to factory)
#   sh bsa-dg-overlay.sh status    # report whether the overlay is active
#   sh bsa-dg-overlay.sh verify    # A/B strace proof that F_GETFL now passes
#
# Must run as root on the MCU2 head unit.
set -eu

KAFEL="/etc/kafel/bsa_server.kafel"
PATCHED="/run/bsa_server.kafel.patched"
MINIJAIL="/bin/minijail0"
# Written once bsa_server has been restarted under the patched policy; gone after a reboot, like the mount.
APPLIED="/run/bsa-dg-overlay.applied"
TAG="[bsa-dg]"

is_mounted() { mount | grep -q " ${KAFEL} "; }

restart_bsa() {
    echo "$TAG restarting bsa_server (btd will briefly log MGT event=0 and reconnect)..."
    sv restart bsa_server >/dev/null 2>&1 || true
    sleep 3
    if pgrep -x bsa_server >/dev/null 2>&1; then
        echo "$TAG bsa_server healthy (pid $(pgrep -x bsa_server | tail -1))."
    else
        echo "$TAG WARNING: bsa_server not running after restart!" >&2
    fi
}

generate() {
    # Always start from the FACTORY file: if our overlay is already mounted, drop it.
    if is_mounted; then umount "$KAFEL"; fi
    # Edit 1: add F_GETFL to the fcntl rule.  Edit 2: add a bare `dup,` syscall.
    # Both are no-ops if a future factory file already contains them.
    sed 's/cmd == F_GETFD || cmd == F_SETFL\([^|]\)/cmd == F_GETFD || cmd == F_SETFL || cmd == F_GETFL\1/' "$KAFEL" \
      | awk '
          /F_GETFL/ { seen_getfl=1 }
          /^[[:space:]]*dup,[[:space:]]*$/ { seen_dup=1 }
          { lines[NR]=$0 }
          /^[[:space:]]*close,[[:space:]]*$/ && !ins { close_line=NR; ins=1 }
          END {
            for (i=1;i<=NR;i++) {
              print lines[i]
              if (i==close_line && !seen_dup) {
                match(lines[i],/^[[:space:]]*/)
                printf "%sdup,\n", substr(lines[i],1,RLENGTH)
              }
            }
          }' > "$PATCHED"
    grep -q 'F_GETFL' "$PATCHED" || { echo "$TAG ERROR: F_GETFL edit did not apply" >&2; exit 1; }
    grep -qE '^[[:space:]]*dup,' "$PATCHED" || { echo "$TAG ERROR: dup edit did not apply" >&2; exit 1; }
}

validate() {
    # Compile-check with minijail before trusting the policy (a parse error here
    # would otherwise make bsa_server fail to start and kill ALL Bluetooth).
    if ! "$MINIJAIL" -n --kafel -S "$PATCHED" -- /bin/true >/dev/null 2>&1; then
        echo "$TAG ERROR: patched policy fails to compile; NOT applying." >&2
        exit 1
    fi
}

cmd_apply() {
    [ "$(id -u)" = 0 ] || { echo "$TAG must run as root" >&2; exit 1; }
    [ -f "$KAFEL" ] || { echo "$TAG ERROR: $KAFEL not found" >&2; exit 1; }
    if is_mounted && [ -f "$APPLIED" ] && pgrep -x bsa_server >/dev/null 2>&1; then
        echo "$TAG already active; the car's Bluetooth is left alone."
        return 0
    fi
    rm -f "$APPLIED"
    generate
    validate
    mount --bind "$PATCHED" "$KAFEL"
    echo "$TAG overlay mounted over $KAFEL (F_GETFL + dup now allowed)."
    restart_bsa
    pgrep -x bsa_server >/dev/null 2>&1 || exit 1
    : > "$APPLIED"
}

cmd_revert() {
    [ "$(id -u)" = 0 ] || { echo "$TAG must run as root" >&2; exit 1; }
    if is_mounted; then
        umount "$KAFEL"
        echo "$TAG overlay removed; $KAFEL back to factory."
        restart_bsa
    else
        echo "$TAG overlay not active; nothing to revert."
    fi
    rm -f "$PATCHED" "$APPLIED"
}

cmd_status() {
    if is_mounted; then
        echo "$TAG ACTIVE — overlay is bind-mounted."
    else
        echo "$TAG inactive — factory policy in effect."
    fi
    printf "%s effective fcntl rule: " "$TAG"
    grep -E 'fcntl \{' "$KAFEL" || true
}

cmd_verify() {
    # A/B proof at the BPF level: connmanctl --help issues fcntl(F_GETFL).
    PROBE="$(command -v connmanctl || true)"
    [ -n "$PROBE" ] || { echo "$TAG verify needs connmanctl; skipping" >&2; exit 0; }
    echo "$TAG under live policy ($KAFEL):"
    timeout 6 strace -f -e trace=fcntl "$MINIJAIL" -n --kafel -S "$KAFEL" -- "$PROBE" --help 2>&1 \
        | grep -E 'F_GETFL' | head -2 || echo "  (no F_GETFL observed)"
}

case "${1:-}" in
    apply)  cmd_apply ;;
    revert) cmd_revert ;;
    status) cmd_status ;;
    verify) cmd_verify ;;
    *) echo "Usage: $0 {apply|revert|status|verify}" >&2; exit 2 ;;
esac
