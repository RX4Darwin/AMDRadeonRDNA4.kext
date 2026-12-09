#!/usr/bin/env bash
# Build amdxc64.dll, Proton's shim for AMD's D3D12 driver extensions, for Wine on macOS with Homebrew's mingw-w64: with it,
# an FSR 3.1 game's D3D12 upscaler through vkd3d-proton asks AMD's amdxcffx64.dll for FSR 4 when FSR4_UPGRADE=1 (see
# docs/fsr2-fsr4-evaluation.md). The source is Valve's, from the submodule lib/wine (ValveSoftware/wine, at the commit the
# parent records), checked out sparse and one commit deep; it is "update = none", so a recursive clone does not fetch all
# of Wine. tools/build/amdxc64/wine/debug.h stands in for Wine's debug macros. LGPL 2.1 (lib/wine/COPYING.LIB).
#
#   tools/build/amdxc64.sh      -> Build/amdxc64/amdxc64.dll (copy it into the prefix's system32 or beside the game)
set -euo pipefail
cd "$(dirname "$0")/../.."
S=lib/wine
url=$(git config -f .gitmodules submodule.$S.url)
commit=$(git ls-files -s "$S" | awk '{print $2}')
[ -n "$commit" ] || { echo "amdxc64: $S is not a submodule here" >&2; exit 1; }
if [ ! -e "$S/.git" ]; then
	command rm -rf "$S"
	git init -q "$S"
	git -C "$S" remote add origin "$url"
	git submodule absorbgitdirs "$S" 2>/dev/null || true
fi
git -C "$S" sparse-checkout init --no-cone
git -C "$S" sparse-checkout set /dlls/amdxc64/ /include/wtypes.idl /include/unknwn.idl /COPYING.LIB /LICENSE
git -C "$S" cat-file -e "$commit^{commit}" 2>/dev/null ||
	git -C "$S" fetch -q --depth 1 --filter=blob:none origin "$commit"
git -C "$S" checkout -q "$commit"

O=Build/amdxc64
mkdir -p "$O"
x86_64-w64-mingw32-widl -I "$S/include" -h -o "$O/amdxc_interfaces.h" "$S/dlls/amdxc64/amdxc_interfaces.idl"
# The .spec's real exports (its stubs are left out).
printf 'LIBRARY amdxc64.dll\nEXPORTS\n%s\n' "$(awk '$2 != "stub" {sub(/\(.*/, "", $3); print "  " $3}' "$S/dlls/amdxc64/amdxc64.spec")" > "$O/amdxc64.def"
x86_64-w64-mingw32-gcc -O2 -shared -DCONST_VTABLE -I tools/build/amdxc64 -I "$O" "$S/dlls/amdxc64/main.c" "$O/amdxc64.def" -static-libgcc -o "$O/amdxc64.dll"
echo "$O/amdxc64.dll from lib/wine $(git -C "$S" log -1 --format='%h %ad' --date=short)"
