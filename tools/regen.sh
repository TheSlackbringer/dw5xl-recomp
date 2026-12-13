#!/usr/bin/env bash
# Generate locally from your own disc; never hand-edit or commit generated C++.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
selection=${1:-all}
# The disc in game/dw5xl decides the profile: PAL SLES_538.60 (recomp/dw5xl) or US SLUS_212.99 (recomp/dw5xl_us,
# derived from the PAL one by tools/us/pal_to_us.py). Generated code goes to the same recomp/dw5xl/... folders.
if [[ -f "$root/game/dw5xl/SLUS_212.99" && ! -f "$root/game/dw5xl/SLES_538.60" ]]; then
    release=us; profiles=dw5xl_us; main_exe=SLUS_212.99; main_toml=dw5xl_us.toml
else
    release=pal; profiles=dw5xl; main_exe=SLES_538.60; main_toml=dw5xl.toml
fi
echo "Generating for the ${release^^} release ($main_exe)" >&2
case "$selection" in
    main|ovl00|ovl01|ovl02|all) ;;
    *) echo 'Usage: tools/regen.sh [main|ovl00|ovl01|ovl02|all]' >&2; exit 2 ;;
esac
regen() (
    local name=$1 profile config executable expected actual tmp
    if [[ "$name" == main ]]; then
        profile=$profiles
        out_profile=dw5xl
        config="$root/recomp/$profile/$main_toml"
        executable=$main_exe
    else
        profile="$profiles/overlays/$name"
        out_profile="dw5xl/overlays/$name"
        config="$root/recomp/$profile/$name.toml"
        case "$name" in
            ovl00) executable=OVL_00.BIN ;;
            ovl01) executable=OVL_01.BIN ;;
            ovl02) executable=OVL_02.BIN ;;
        esac
    fi
    if [[ ! -f "$root/game/dw5xl/$executable" ]]; then
        echo "Missing your disc file: game/dw5xl/$executable" >&2
        return 1
    fi
    if [[ "$name" != main ]]; then
        expected=$(awk '{print $1}' "$root/recomp/$profile/input.sha256")
        actual=$(sha256sum "$root/game/dw5xl/$executable" | awk '{print $1}')
        if [[ "$actual" != "$expected" ]]; then
            echo "Unsupported $name; input SHA256 does not match the profile" >&2
            return 1
        fi
    fi
    tmp=$(mktemp -d)
    trap 'rm -rf -- "$tmp"' EXIT
    awk -v root="$root" -v profile="$profile" -v executable="$executable" -v output="$tmp/output/" '
        /^input = / { print "input = \"" root "/game/dw5xl/" executable "\""; next }
        /^ghidra_output = / { print "ghidra_output = \"" root "/recomp/" profile "/ghidra_functions.code.csv\""; next }
        /^output = / { print "output = \"" output "\""; next }
        { print }
    ' "$config" > "$tmp/config.toml"
    if ! "$root/external/PS2Recomp/build/ps2xRecomp/ps2_recomp" "$tmp/config.toml" > "$root/recomp/$profile/recomp.log" 2>&1; then
        echo "Generation failed; see recomp/$profile/recomp.log" >&2
        return 1
    fi
    mkdir -p "$root/recomp/$out_profile/output"
    rsync -rc --delete --itemize-changes "$tmp/output/" "$root/recomp/$out_profile/output/" > "$tmp/changes.txt"
    head -50 "$tmp/changes.txt"
 )
cd "$root"
if [[ "$selection" == main || "$selection" == all ]]; then regen main; fi
if [[ "$selection" == ovl00 || "$selection" == all ]]; then regen ovl00; fi
if [[ "$selection" == ovl01 || "$selection" == all ]]; then regen ovl01; fi
if [[ "$selection" == ovl02 || "$selection" == all ]]; then regen ovl02; fi
if [[ "$selection" == main || "$selection" == all ]]; then
    # Translate verified VU1 payloads from your own PAL executable into ignored local C++ (never commit it), with
    # the C++ translator (issue 025 Step 6; build it first: cmake --build app/build --target dw5xl_vu1lift).
    # Stop on input/translation errors rather than silently compiling stale lifted output.
    lifter="${DW5XL_VU1LIFT:-$root/app/build/dw5xl_vu1lift}"
    mkdir -p "$root/recomp/dw5xl/vu1" "$root/recomp/dw5xl/vu0"
    "$lifter" --sharded "$root/game/dw5xl/$main_exe" "$root/recomp/dw5xl/vu1"
    # Issue 025: the VU0 microprograms (VCALLMS) from the same executable, into recomp/dw5xl/vu0/.
    "$lifter" --vu0 "$root/game/dw5xl/$main_exe" "$root/recomp/dw5xl/vu0/dw5xl_vu0_lifted.cpp"
    # Issue 009 v4.5: the disc's IOP modules into recomp/dw5xl/iop/ (build it first: --target dw5xl_ioplift; a new
    # folder needs a CMake re-configure before the game build picks it up).
    # The IOP module list is checked against the PAL disc's modules; on the US disc a mismatch only means the IOP
    # code stays interpreted (slower sound/IO processor, same behaviour).
    if ! "${DW5XL_IOPLIFT:-$root/app/build/dw5xl_ioplift}" "$root/game/dw5xl/MODULES" "$root/recomp/dw5xl/iop"; then
        if [[ $release == us ]]; then
            echo "US IOP modules differ from the PAL ones: IOP code stays interpreted" >&2
            rm -rf -- "${root:?}/recomp/dw5xl/iop"
        else
            exit 1
        fi
    fi
fi
