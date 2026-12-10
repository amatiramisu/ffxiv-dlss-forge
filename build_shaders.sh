#!/usr/bin/env bash
# Compiles the HLSL in src/ to DXBC with Microsoft's d3dcompiler_47 (under Proton) into generated headers.
# Run after editing the HLSL; build.sh uses the generated headers. CPU only: no graphics device.
set -euo pipefail
cd "$(dirname "$0")"
ZIG="${ZIG:-$(command -v zig || realpath ../../tools/ziglang/ziglang/zig)}"
COMPILER_DLL="${D3DCOMPILER:-$HOME/Games/FFXIV/game/d3dcompiler_47.dll}"
resolve_proton() {
	if [[ -n "${PROTONPATH:-}" ]]; then
		printf '%s\n' "$PROTONPATH"
		return 0
	fi
	local compat="$HOME/.local/share/Steam/compatibilitytools.d"
	if [[ -d "$compat/Proton-Wineland Latest-x86_64_v3" ]]; then
		printf '%s\n' "$compat/Proton-Wineland Latest-x86_64_v3"
		return 0
	fi
	local candidates=("$compat"/proton-wineland-ffxiv-*)
	if [[ -d "${candidates[0]:-}" ]]; then
		printf '%s\n' "${candidates[@]}" | sort -V | tail -n 1
		return 0
	fi
	echo "No Proton installation found; set PROTONPATH" >&2
	return 1
}
PROTON="$(resolve_proton)"
work="$(mktemp -d /tmp/forge-shaderc.XXXXXX)"
trap 'rm -rf "$work"' EXIT

"$ZIG" c++ -target x86_64-windows-gnu -std=c++20 -O2 -Wl,--subsystem,windows -o "$work/shaderc.exe" tools/shaderc.cpp
rm -f "$work"/*.pdb
cp "$COMPILER_DLL" "$work/d3dcompiler_47.dll"

# compile <name> <array:entry:DEFINE[:profile]>...
compile() {
	local name="$1"
	shift
	local rc=0
	WINEPREFIX="${FORGE_TEST_PREFIX:-$PWD/build/proton/pfx}" PROTONPATH="$PROTON" GAMEID=umu-0 WINEDLLOVERRIDES="d3dcompiler_47=n" \
		umu-run "$work/shaderc.exe" "Z:$PWD/src/$name.hlsl" "Z:$work/$name.h" "$@" \
		> "$work/umu.out" 2>&1 < /dev/null || rc=$?
	cat "$work/$name.h.log" 2>/dev/null || true
	if [[ "$rc" -ne 0 || ! -s "$work/$name.h" ]]; then
		tail -20 "$work/umu.out" >&2
		echo "$name: shader compilation failed (umu-run exit $rc)" >&2
		exit 1
	fi
	mv "$work/$name.h" "src/$name.h"
	echo "src/$name.h updated"
}

compile nr_shaders nr_stats:stats:STATS nr_pack_color:pack_color:PACK_COLOR nr_pack_guides:pack_guides:PACK_GUIDES nr_pack_work:pack_work:PACK_WORK nr_pack_mask:pack_mask:PACK_MASK nr_resolve:resolve:RESOLVE:ps_5_0 nr_output_vs:output_vs:OUTPUT_VS:vs_5_0
compile motion_diagnostic_shaders motion_probe:probe:PROBE
