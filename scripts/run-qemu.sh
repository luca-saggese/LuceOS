#!/usr/bin/env bash
# run-qemu.sh — Launch NovaOS in QEMU with OVMF UEFI firmware
#
# Usage: run-qemu.sh <nova.img> <OVMF_CODE.fd> [OVMF_VARS.fd] [--gdb]
#
# Features:
#   - UEFI boot via OVMF
#   - Serial output to stdio (so you can see kernel debug messages)
#   - QEMU monitor on stdio (Ctrl+A C to switch, Ctrl+A X to quit)
#   - Optionally starts GDB stub on port 1234 (--gdb flag)
#   - 2048 MiB RAM by default (override with NOVA_RAM_MB)
#   - Resizable VGA window and serial output
#   - Absolute USB pointer that can move out of the window freely
#
# GDB usage (when --gdb is passed):
#   gdb kernel.elf
#   (gdb) target remote :1234
#   (gdb) hbreak KiSystemStartup
#   (gdb) continue

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
DISK_IMG="${1:-$ROOT_DIR/build/nova.img}"

# Debian and Homebrew package the same firmware under different names.
if [ -n "${2:-}" ]; then
    OVMF_CODE="$2"
elif [ "$(uname)" = Darwin ] && command -v brew >/dev/null 2>&1; then
    OVMF_CODE="$(brew --prefix qemu)/share/qemu/edk2-x86_64-code.fd"
else
    OVMF_CODE="/usr/share/OVMF/OVMF_CODE.fd"
fi
if [ -n "${3:-}" ]; then
    OVMF_VARS="$3"
elif [ "$(uname)" = Darwin ] && command -v brew >/dev/null 2>&1; then
    OVMF_VARS="$(brew --prefix qemu)/share/qemu/edk2-i386-vars.fd"
else
    OVMF_VARS="/usr/share/OVMF/OVMF_VARS.fd"
fi
GDB_MODE=0
RAM_MB="${NOVA_RAM_MB:-2048}"

if ! [[ "$RAM_MB" =~ ^[0-9]+$ ]] || (( RAM_MB < 1024 )); then
    echo "ERROR: NOVA_RAM_MB must be an integer of at least 1024 (current: $RAM_MB)." >&2
    exit 1
fi

# Parse remaining args
for arg in "${@:4}"; do
    if [ "$arg" = "--gdb" ]; then
        GDB_MODE=1
    fi
done

# -------------------------------------------------------------------------
# Validation
# -------------------------------------------------------------------------

if ! command -v qemu-system-x86_64 &>/dev/null; then
    echo "ERROR: qemu-system-x86_64 not found."
    echo "Install: sudo apt install qemu-system-x86"
    exit 1
fi

if [ ! -f "$DISK_IMG" ]; then
    echo "ERROR: Disk image not found: $DISK_IMG"
    echo "Build it with: cmake --build '$ROOT_DIR/build'"
    exit 1
fi

if [ ! -f "$OVMF_CODE" ]; then
    echo "ERROR: OVMF firmware not found: $OVMF_CODE"
    echo "Install OVMF (Linux: sudo apt install ovmf; macOS: brew install qemu),"
    echo "or pass its path as the second argument."
    exit 1
fi

# -------------------------------------------------------------------------
# QEMU command
# -------------------------------------------------------------------------

QEMU_ARGS=(
    -machine q35
    -cpu qemu64,+rdtscp,+xsave,+xsaveopt,+avx,+f16c,+smep,+smap
    -m "${RAM_MB}M"
    -smp 4
    -drive "if=pflash,format=raw,readonly=on,file=${OVMF_CODE}"
    -drive "format=raw,file=${DISK_IMG}"
    -serial file:/tmp/nova-qemu-settings-serial.log
    -monitor stdio
    -vga std
    -nic none
)

# Fit the guest framebuffer as the host window is resized.
if [ "$(uname)" = Darwin ]; then
    QEMU_ARGS+=( -display cocoa,zoom-to-fit=on,full-grab=off )
elif qemu-system-x86_64 -display help | awk '$1 == "gtk" { found = 1 } END { exit !found }'; then
    QEMU_ARGS+=( -display gtk,zoom-to-fit=on,grab-on-hover=off )
fi

# Sound: an Intel HD Audio card.  NOVA_AUDIO picks QEMU's audio backend
# ("pa", "pipewire", "alsa", "none", or "wav,path=out.wav" to record);
# by default the host's sound server, else a silent card.
if [ -z "${NOVA_AUDIO:-}" ]; then
    RUNDIR="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"
    if [ -S "$RUNDIR/pulse/native" ] || [ -n "${PULSE_SERVER:-}" ]; then NOVA_AUDIO=pa
    elif [ -S "$RUNDIR/pipewire-0" ]; then NOVA_AUDIO=pipewire
    elif [ "$(uname)" = Darwin ]; then NOVA_AUDIO=coreaudio
    else NOVA_AUDIO=none
    fi
fi
QEMU_ARGS+=( -audiodev "${NOVA_AUDIO%%,*},id=snd0${NOVA_AUDIO#"${NOVA_AUDIO%%,*}"}"
             -device intel-hda -device hda-output,audiodev=snd0 )

# Data disk: NovaOS keeps drive C: here (it formats an empty disk on first
# boot).  It sits beside the boot image, so rebuilding NovaOS keeps your files.
DATA_IMG="$(dirname "$DISK_IMG")/nova-data.img"
if [ ! -f "$DATA_IMG" ]; then
    truncate -s 256M "$DATA_IMG"
    echo "Created an empty 256 MiB data disk: $DATA_IMG"
fi
QEMU_ARGS+=( -drive "format=raw,file=${DATA_IMG}" )

if [ -f "$OVMF_VARS" ]; then
    VARS_COPY="/tmp/nova_ovmf_vars_$$.fd"
    cp "$OVMF_VARS" "$VARS_COPY"
    trap "rm -f '$VARS_COPY'" EXIT
    QEMU_ARGS+=(
        -drive "if=pflash,format=raw,file=${VARS_COPY}"
    )
fi

# GDB stub
if [ "$GDB_MODE" = "1" ]; then
    QEMU_ARGS+=(
        -s              # Shorthand for -gdb tcp::1234
        -S              # Freeze CPU at startup; wait for GDB 'continue'
    )
    echo "GDB mode: QEMU will wait for GDB connection on port 1234"
    echo "  Launch GDB with: gdb kernel.elf -ex 'target remote :1234'"
fi

# -------------------------------------------------------------------------
# Launch
# -------------------------------------------------------------------------

echo "Starting NovaOS..."
echo "  Disk:  $DISK_IMG"
echo "  OVMF:  $OVMF_CODE"
echo "  RAM:   ${RAM_MB} MiB"
echo "  GDB:   $([ $GDB_MODE = 1 ] && echo 'port 1234' || echo 'disabled')"
echo ""
echo "Serial output (COM1) follows. Press Ctrl+C to quit."
echo "============================================================"

exec qemu-system-x86_64 "${QEMU_ARGS[@]}"
