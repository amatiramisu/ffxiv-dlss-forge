#!/usr/bin/env bash
# Cross-builds the add-on (and the Proton test harness) for x86_64 Windows with zig's clang + mingw-w64.
set -euo pipefail
cd "$(dirname "$0")"
ZIG="${ZIG:-$(command -v zig || realpath ../../tools/ziglang/ziglang/zig)}"
mkdir -p build
version=${FORGE_VERSION:-}
if [[ -z "$version" ]]; then
	# An untagged release build or source archive may be ahead of the local tags.
	tag=$(git describe --tags --match 'v[0-9]*' --abbrev=0 2>/dev/null || true)
	version=$(printf '%s\n' v1.3.5 "$tag" | sort -V | tail -n 1)
fi
if [[ ! "$version" =~ ^v[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
	echo "Expected FORGE_VERSION in vX.Y.Z format" >&2
	exit 1
fi

COMMON=(-target x86_64-windows-gnu -std=c++20 -O2 -fno-sanitize=all -fno-exceptions -fno-rtti
	-Wall -Wno-unused-function -Wno-missing-braces -Wno-unknown-attributes -Wno-date-time
	-Iinclude/shim -Iinclude/reshade -Iinclude/imgui -Iinclude/vulkan -Isrc
	-DNOMINMAX -DUNICODE -D_UNICODE)
CORE=(src/ngx_hook.cpp src/motion_vectors.cpp src/motion_diagnostics.cpp src/nr_bridge.cpp src/nr_dll.cpp src/nr_sliders.cpp src/nr_sliders_data.S src/desktop.cpp src/settings.cpp src/log.cpp)

# ReShade (MSVC) returns structures from member functions through a hidden pointer, this GNU-ABI build in RAX:
# ReShade methods returning api:: structures must stay out of the add-on (they wrote to address 0 at runtime)
if grep -nE '(get_back_buffer|get_current_back_buffer|get_resource_desc|get_resource_view_desc|get_resource_from_view|find_technique|find_uniform_variable|find_texture_variable)[[:space:]]*\(' src/addon.cpp; then
	echo "src/addon.cpp calls a ReShade method that returns a structure; use the native object instead" >&2
	exit 1
fi

# ReShade reads the Windows file version when registering an add-on.
number=${version#v}
"$ZIG" rc /d "FORGE_VERSION_NUMBERS=${number//./,},0" /d "FORGE_VERSION_TEXT=\"$number\"" -- src/version.rc build/version.res
"$ZIG" c++ "${COMMON[@]}" -shared -o build/ffxiv-dlss-forge.addon64 -DFORGE_VERSION=\"$version\" src/addon.cpp src/updates.cpp "${CORE[@]}" build/version.res -lwinhttp -ladvapi32 -luser32 -lversion
rm -f build/*.lib build/*.pdb

# Test programs only on request (--tests); their sources stay out of the repository
if [[ "${1:-}" == "--tests" ]]; then
	"$ZIG" c++ -std=c++20 -O2 -Wall -Wextra -Werror -Isrc test/nr_contract.cpp -o build/nr-contract-test
	build/nr-contract-test
	# Windowless test programs: no console window opens under Wine; results go to their .log files
	"$ZIG" c++ "${COMMON[@]}" -Wl,--subsystem,windows -o build/forge-harness.exe test/harness.cpp test/motion_capture.cpp "${CORE[@]}" -ld3d11 -ldxgi -ladvapi32 -luser32 -lversion
	# CPU-only: the snippet's weight table read from the file
	"$ZIG" c++ "${COMMON[@]}" -Wl,--subsystem,windows -o build/forge-dllinfo.exe test/dllinfo.cpp src/nr_dll.cpp src/log.cpp -lversion
	"$ZIG" c++ "${COMMON[@]}" -Wl,--subsystem,windows -o build/forge-interop.exe test/interop.cpp -ld3d11 -ldxgi
	# DLSS NR through NGX's Vulkan API on DXVK's own device
	"$ZIG" c++ "${COMMON[@]}" -Wl,--subsystem,windows -o build/forge-nrvk.exe test/nrvk.cpp "${CORE[@]}" -ld3d11 -ldxgi -ladvapi32 -luser32 -lversion
	if [[ -f tests/run.py ]]; then
		python3 -B tests/run.py --zig "$ZIG" --build-only
		python3 -B tests/test_resolution_capture.py
	fi
	if [[ -f test/motion_capture_reader.py ]]; then
		python3 -B test/motion_capture_reader.py
	fi
	rm -f build/*.pdb build/tests/*.pdb
fi
ls -la build
