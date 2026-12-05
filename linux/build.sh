#!/bin/sh
# Builds marstop, the Marstek terminal dashboard, on Linux.
#
#   ./build.sh               build linux/build/marstop
#   ./build.sh --deps        first install the compiler (apt, dnf, pacman or zypper; asks for sudo)
#   ./build.sh --install     also copy it to ~/.local/bin (no sudo)
#   ./build.sh --system      also copy it to /usr/local/bin (asks for sudo)
#   ./build.sh --clean       remove the build folder first
#
# No libraries are needed: Bluetooth goes through BlueZ on the system D-Bus,
# Wi-Fi is plain UDP. Only a C++17 compiler.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
out="$here/build"
deps=0 install=0 system=0 clean=0
for a in "$@"; do
    case "$a" in
        --deps) deps=1 ;;
        --install) install=1 ;;
        --system) system=1 ;;
        --clean) clean=1 ;;
        -h|--help) sed -n '2,11p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) echo "Unknown option: $a (try --help)" >&2; exit 2 ;;
    esac
done

if [ ! -f "$here/../src/json.h" ]; then
    echo "Run this from a full copy of the repository: linux/ needs ../src/json.h." >&2
    exit 1
fi

if [ "$deps" = 1 ]; then
    if command -v apt-get >/dev/null; then sudo apt-get update && sudo apt-get install -y g++
    elif command -v dnf >/dev/null; then sudo dnf install -y gcc-c++
    elif command -v pacman >/dev/null; then sudo pacman -S --needed --noconfirm gcc
    elif command -v zypper >/dev/null; then sudo zypper install -y gcc-c++
    else echo "Unknown package manager: install g++ yourself." >&2; exit 1
    fi
fi

cxx=${CXX:-}
if [ -z "$cxx" ]; then
    for c in g++ clang++ c++; do
        if command -v "$c" >/dev/null; then cxx=$c; break; fi
    done
fi
if [ -z "$cxx" ]; then
    echo "No C++ compiler found. Install one with:  ./build.sh --deps" >&2
    echo "(or by hand: sudo apt install g++)" >&2
    exit 1
fi

[ "$clean" = 1 ] && rm -rf "$out"
mkdir -p "$out/obj"

flags="-std=c++17 -O2 -Wall -Wextra -pthread ${CXXFLAGS:-}"
jobs=$(nproc 2>/dev/null || echo 2)
# A Raspberry Pi with 1 GB runs out of memory with 4 compilers at once.
mem=$(awk '/MemTotal/ {print int($2 / 1024)}' /proc/meminfo 2>/dev/null || echo 4096)
[ "$mem" -lt 1500 ] && [ "$jobs" -gt 2 ] && jobs=2

echo "Compiler: $($cxx --version | head -n 1)"
echo "Building with $jobs parallel jobs (a Raspberry Pi 3 takes about 2 minutes)..."
start=$(date +%s)

# Rebuild an object when its source or any header is newer.
newest_header=$(ls -t "$here"/src/*.h "$here/../src/json.h" | head -n 1)
pids="" running=0 failed=0
for src in "$here"/src/*.cpp; do
    obj="$out/obj/$(basename "$src" .cpp).o"
    if [ -f "$obj" ] && [ "$obj" -nt "$src" ] && [ "$obj" -nt "$newest_header" ]; then continue; fi
    echo "  $(basename "$src")"
    $cxx $flags -c "$src" -o "$obj" &
    pids="$pids $!"
    running=$((running + 1))
    # At most $jobs compilers at once: wait for the batch before starting more.
    if [ "$running" -ge "$jobs" ]; then
        for p in $pids; do wait "$p" || failed=1; done
        pids="" running=0
    fi
done
for p in $pids; do wait "$p" || failed=1; done
[ "$failed" = 1 ] && { echo "Build failed." >&2; exit 1; }

$cxx -pthread "$out"/obj/*.o -o "$out/marstop"
echo "Built $out/marstop in $(( $(date +%s) - start )) s"

if [ "$install" = 1 ]; then
    mkdir -p "$HOME/.local/bin"
    cp "$out/marstop" "$HOME/.local/bin/marstop"
    echo "Installed to ~/.local/bin/marstop"
    case ":$PATH:" in *":$HOME/.local/bin:"*) ;; *)
        echo "~/.local/bin is not on your PATH yet: log out and in again, or run it as ~/.local/bin/marstop" ;;
    esac
fi
if [ "$system" = 1 ]; then
    sudo install -m 755 "$out/marstop" /usr/local/bin/marstop
    echo "Installed to /usr/local/bin/marstop"
fi

# Bluetooth hints: the build works without Bluetooth, but the Bluetooth link needs it on.
if command -v bluetoothctl >/dev/null; then
    if ! bluetoothctl show 2>/dev/null | grep -q "Powered: yes"; then
        echo
        echo "Bluetooth is off. To use the Bluetooth link, turn it on:"
        echo "  bluetoothctl power on"
        echo "If that fails, the radio is blocked:  sudo rfkill unblock bluetooth"
    fi
else
    echo
    echo "BlueZ (bluetoothctl) is not installed. For the Bluetooth link: sudo apt install bluez"
    echo "The Wi-Fi link works without it."
fi
