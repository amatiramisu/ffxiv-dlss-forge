# FFXIV DLSS Forge

A ReShade add-on for FFXIV's DLSS(5) specifically for Linux: DLAA, render resolution, presets, exposure, DSR desktop resolutions and DLSS 5 neural rendering.

## Install

Download the zip from [Releases](https://github.com/amatiramisu/ffxiv-dlss-forge/releases) and extract `ffxiv-dlss-forge.addon64` next to `ffxiv_dx11.exe`. 
Select NVIDIA DLSS in the game's Graphics Settings. Use the ReShade Overlay for the Forge.

Forge checks GitHub once per game launch for a newer stable release. Click the version notice to open the release page. Under **Diagnostics**, use **Check now** to check again at any time, even with **Check for updates at startup** disabled. To disable automatic checks before launching the game, set CheckForUpdates=0 in the FFXIV_DLSS_FORGE section of ReShade.ini.

DLSS 5 needs `nvngx_dlssnr.dll` next to `ffxiv_dx11.exe`.

For DSR and DL-DSR on Linux, use [FFXIV Proton-GE](https://github.com/amatiramisu/ffxiv-proton-ge). This fork tracks [GloriousEggroll's proton-ge-custom](https://github.com/GloriousEggroll/proton-ge-custom) and adds the display modes and downsampling controls that Forge uses.

## DLSS 5 image quality

Below 100% **Model resolution**, Forge applies the model's changes to the full-size SDR image. This keeps fine detail in areas the model leaves alone.

If neural edits flicker, select **After upscaling** and turn on **Stabilize neural edits** under **Input and resolution**. Leave **Motion-guided history** on so Forge can track edits using the game's motion vectors and depth.

Stabilization is off by default. It can soften moving details and uses about 95 MiB of extra VRAM at 4K. Use **Wipe** to compare the original frame with the stabilized result. **Side by side** and inspection views pause stabilization.

## Misc

Unlike D3D12 bridges, Forge runs DLSS 5 straight on DXVK's Vulkan device, so it skips `vkd3d-proton`, a second GPU device, and the ReShade D3D12 headaches altogether. If you actually want the D3D12 fallback, set `FORGE_NR_BACKEND=d3d12` with `WINEDLLOVERRIDES=d3d12,d3d12core=n`.

Only sharing what I am personally working on and using github as my backup for this.
Could be helpful if this ever get found. Could not. Don't care.

## Build

```sh
./build.sh
```

The build needs zig. `build.sh` writes the add-on to `build/`. `build_shaders.sh` regenerates `src/nr_shaders.h` with Microsoft's `d3dcompiler_47.dll` under Proton.

The overlay, update checker and Windows file metadata use the source version (v1.4.0) or the nearest release tag if it is newer. To override the version for a build, run `FORGE_VERSION=v1.4.0 ./build.sh`.

## License

MIT. The headers in `include/` keep their own licenses.
