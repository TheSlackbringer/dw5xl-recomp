#!/usr/bin/env bash
# One-step preparation for a Windows build, run in WSL2 (Ubuntu 24.04) from the repository root.
#
#   tools/windows/prepare-from-wsl.sh --xl "/mnt/c/Games/DW5XL.iso" \
#       [--dw5 "/mnt/c/Games/DW5.iso"] [--textures "/mnt/c/Games/dw5 textures"] [--dest /mnt/c/src/dw5xl]
#
# It installs the Linux build tools (asks for your password once), extracts your Xtreme Legends disc into
# game/dw5xl, builds the recompiler and the VU/IOP translators, generates the game code from your disc, and
# writes a complete Windows source folder to --dest (default /mnt/c/src/dw5xl, which is C:\src\dw5xl):
# sources, generated code, dependencies, and your game folder. Then build and play on Windows with
# tools\windows\play-setup.ps1.
#
# Safe to run again: finished steps are skipped, and the Windows folder is updated in place.
# Everything it writes from your disc stays on your PC: never publish the Windows folder or the game folder.
set -euo pipefail

xl="" dw5="" textures="" dest="/mnt/c/src/dw5xl"
while (($#)); do
    case "$1" in
        --xl) xl=$2; shift 2 ;;
        --dw5) dw5=$2; shift 2 ;;
        --textures) textures=$2; shift 2 ;;
        --dest) dest=$2; shift 2 ;;
        -h|--help) sed -n '2,15p' "$0"; exit 0 ;;
        *) echo "Unknown option: $1 (see --help)" >&2; exit 2 ;;
    esac
done

root=$(cd "$(dirname "$0")/../.." && pwd)
cd "$root"
step() { printf '\n\033[1m== %s\033[0m\n' "$*"; }
fail() { printf '\033[31merror: %s\033[0m\n' "$*" >&2; exit 1; }
jobs=$(nproc)

case "$root" in /mnt/*) fail "keep the Linux checkout inside WSL (for example ~/dw5xl), not under /mnt: it is many times faster" ;; esac
[[ -n "$xl" || -f game/dw5xl/SLUS_212.99 || -f game/dw5xl/SLES_538.60 ]] || fail "give your Xtreme Legends disc image with --xl"
[[ -z "$xl" || -f "$xl" ]] || fail "not found: $xl"
[[ -z "$dw5" || -f "$dw5" ]] || fail "not found: $dw5"
[[ -z "$textures" || -d "$textures" ]] || fail "not a folder: $textures"

step "1/8 Build tools"
packages=(clang lld cmake ninja-build git rsync pkg-config libarchive-tools
    libavcodec-dev libavformat-dev libavutil-dev libswresample-dev libswscale-dev libvulkan-dev
    libasound2-dev libpulse-dev libx11-dev libxrandr-dev libxinerama-dev libxcursor-dev libxi-dev
    libgl-dev libwayland-dev libxkbcommon-dev)
missing=()
for p in "${packages[@]}"; do dpkg -s "$p" >/dev/null 2>&1 || missing+=("$p"); done
if ((${#missing[@]})); then
    sudo apt-get update
    sudo apt-get install -y "${missing[@]}"
else
    echo "all installed"
fi

step "2/8 Your Xtreme Legends disc"
if [[ -f game/dw5xl/SLUS_212.99 || -f game/dw5xl/SLES_538.60 ]]; then
    echo "already extracted in game/dw5xl"
else
    mkdir -p game/dw5xl
    bsdtar -xf "$xl" -C game/dw5xl
    chmod -R u+w game/dw5xl
fi
if [[ -f game/dw5xl/SLUS_212.99 ]]; then exe=SLUS_212.99 serial=SLUS-21299
elif [[ -f game/dw5xl/SLES_538.60 ]]; then exe=SLES_538.60 serial=SLES-53860
else fail "game/dw5xl holds no SLUS_212.99 (US) or SLES_538.60 (PAL): is that the Xtreme Legends disc?"; fi
echo "release: $exe"

step "3/8 Recompiler"
if [[ -x external/PS2Recomp/build/ps2xRecomp/ps2_recomp || -x external/PS2Recomp/build/ps2_recomp ]] ||
   find external/PS2Recomp/build -maxdepth 3 -name ps2_recomp -type f -perm -u+x 2>/dev/null | grep -q .; then
    echo "already built"
else
    CC=clang CXX=clang++ cmake -S external/PS2Recomp -B external/PS2Recomp/build -G Ninja \
        -DCMAKE_BUILD_TYPE=RelWithDebInfo -DPS2X_BUILD_RUNTIME=OFF -DPS2X_BUILD_ANALYZER=OFF \
        -DPS2X_BUILD_TEST=OFF -DPS2X_BUILD_STUDIO=OFF
    cmake --build external/PS2Recomp/build --target ps2_recomp -j "$jobs"
fi

step "4/8 Renderer (paraLLEl-GS) with this project's patches"
pgs=app/deps/parallel-gs
rev=cc6184af7e0c03da603045ca371ffa5dae9b0655
[[ -d $pgs/.git ]] || git clone https://github.com/Arntzen-Software/parallel-gs.git "$pgs"
[[ $(git -C "$pgs" rev-parse HEAD) == "$rev" ]] || git -C "$pgs" checkout -q "$rev" ||
    fail "$pgs is not at the pinned revision and cannot be switched (local changes?)"
git -C "$pgs" submodule update --init Granite
git -C "$pgs/Granite" submodule update --init third_party/volk third_party/khronos/vulkan-headers
# A stamp records which patch set is applied; any change (a new patch, an update) resets and re-applies all of them.
stamp=$(cat "$root"/vendor/parallel-gs-patches/*.patch | sha256sum | cut -c1-64)
if [[ -f $pgs/.dw5xl-patches && $(cat "$pgs/.dw5xl-patches") == "$stamp" ]]; then
    echo "patches already applied"
else
    git -C "$pgs" checkout -q -- .
    git -C "$pgs" clean -fdq -e .dw5xl-patches
    for patch in "$root"/vendor/parallel-gs-patches/*.patch; do
        git -C "$pgs" apply "$patch" || fail "$(basename "$patch") does not apply: remove $pgs and run this again"
        echo "applied $(basename "$patch")"
    done
    echo "$stamp" > "$pgs/.dw5xl-patches"
fi

step "5/8 VU and IOP translators"
if [[ ! -f app/build/build.ninja ]]; then
    # -fuse-ld=lld: CMAKE_LINKER_TYPE needs CMake 3.29, Ubuntu 24.04 has 3.28.
    CC=clang CXX=clang++ cmake -S app -B app/build -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_EXE_LINKER_FLAGS=-fuse-ld=lld -DCMAKE_SHARED_LINKER_FLAGS=-fuse-ld=lld \
        -DPS2X_ENABLE_VULKAN_GS=ON -DPS2X_PARALLEL_GS_SOURCE_DIR="$root/$pgs" -DPS2X_ENABLE_AGRESSIVE_LOGS=OFF
fi
cmake --build app/build --target dw5xl_vu1lift dw5xl_ioplift -j "$jobs"

step "6/8 Game code from your disc (takes a while)"
tools/regen.sh all

step "7/8 Windows inputs"
for dep in imgui-src raylib-src rlimgui-src; do
    if [[ ! -d app/deps/$dep ]]; then
        [[ -d app/build/_deps/$dep ]] || fail "app/build/_deps/$dep missing (the configure step downloads it)"
        cp -a "app/build/_deps/$dep" "app/deps/$dep"
    fi
done
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
tools/windows/pack-inputs.sh --full "$work/inputs.tar.gz"
lifted=(recomp/dw5xl/vu1 recomp/dw5xl/vu0)
[[ -d recomp/dw5xl/iop ]] && lifted+=(recomp/dw5xl/iop)
tar -czf "$work/lifted.tar.gz" "${lifted[@]}"

step "8/8 Windows folder: $dest"
mkdir -p "$dest"
# The generated code is replaced as a whole, so nothing from an older generation stays behind.
rm -rf -- "$dest/recomp/dw5xl/output" "$dest/recomp/dw5xl/overlays" "$dest/recomp/dw5xl/vu1" "$dest/recomp/dw5xl/vu0" "$dest/recomp/dw5xl/iop"
tar -xzf "$work/inputs.tar.gz" -C "$dest"
tar -xzf "$work/lifted.tar.gz" -C "$dest"
# The game folder: keep saves, settings and textures already on the Windows side.
mkdir -p "$dest/game/dw5xl"
rsync -rt --exclude mc0/ --exclude dw5xl.ini --exclude textures/ game/dw5xl/ "$dest/game/dw5xl/"
if [[ -n "$dw5" ]]; then
    echo "copying the DW5 disc image for Load Original"
    rsync -t "$dw5" "$dest/game/"
fi
if [[ -n "$textures" ]]; then
    echo "copying the texture pack"
    mkdir -p "$dest/game/dw5xl/textures/$serial/replacements"
    rsync -rt "$textures"/ "$dest/game/dw5xl/textures/$serial/replacements/"
fi

win=$(wslpath -w "$dest" 2>/dev/null || echo "$dest")
cat <<EOF

Done. On Windows, open PowerShell and run:

    cd "$win"
    powershell -ExecutionPolicy Bypass -File tools\\windows\\play-setup.ps1

It builds the game and makes a "Play DW5XL" launcher, then prints the Steam settings for your controller.
EOF
