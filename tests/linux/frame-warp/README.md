# Frame Warp checks

## Camera math

From the repository root on Linux, build with assertions enabled.

```sh
c++ -std=c++20 -O2 tests/frame_warp_regression.cpp -o /tmp/tux-warp-math
/tmp/tux-warp-math
```

This exercises 4,375 camera combinations, including high magnification, steep pitches, ultrawide aspect
ratios, diagonal turns and rest. It checks the centre ray, corner coverage, monotonicity, the inverse
edge curve and rejection of stale history. It requires neither the game nor an NVIDIA driver.

## Optional hardware test

`verify.cpp` uses the plugin's D3D12 NGX adapter and the exact weapon mask, edge and guide passes. It creates
synthetic textures and a direct command queue. It opens no game or swap chain. It needs an NVIDIA GPU,
a working NGX driver bridge, D3DCompiler 47 and a locally supplied `nvngx_latewarp.dll` for hardware runs.
Use a separate test folder. Keep the runtime and all output outside the source tree.

Example Linux cross-build with clang-cl, lld and an xwin SDK. Set `SDK` to your Windows sysroot,
`CPPWINRT` to its versioned Windows Kits `cppwinrt` include directory and `LAB` to a scratch directory.
The NGX library in Streamline must be the actual Git LFS object.

```sh
set -eu
repo="$PWD"
ngx="$repo/extern/Streamline/external/ngx-sdk"
mkdir -p "$LAB"
cd "$LAB"
clang-cl --target=x86_64-pc-windows-msvc /winsysroot "$SDK" /nologo /std:c++20 /EHsc /O1 /MD /W2 \
  /DUNICODE /D_UNICODE /D_CRT_SECURE_NO_WARNINGS /I "$repo/extern/vendor/DirectX-Headers/include" \
  /I "$repo/src" /I "$ngx/include" /I "$CPPWINRT" "$repo/tests/linux/frame-warp/verify.cpp" \
  /Fe:warp-verify.exe -fuse-ld=lld /link /threads:1 d3d12.lib dxgi.lib dxguid.lib d3dcompiler.lib \
  winmm.lib user32.lib gdi32.lib advapi32.lib shell32.lib ole32.lib runtimeobject.lib \
  "$ngx/lib/Windows_x86_64/nvsdk_ngx_d.lib"
```

Run from that folder in a separate Proton prefix configured for DXVK, vkd3d-proton, NVAPI and NGX.
Supply the optional runtime beside the executable. A virtual X screen suffices. The executable returns
nonzero on failure. Use the following arguments individually.

| Argument | Checks |
| --- | --- |
| `compile` | Compile both embedded compute shaders to Shader Model 5 without creating a device. |
| None | Compare raw and resolved turns in both directions, a small turn, identity, zoom, a foreground mask and a third-person pivot. Check starts, stops, reversal with two object velocities and preservation of the source motion texture. |
| `full` | Exercise a 2560×1600 turn with 1706×1066 depth and motion. |
| `timing` | Collect GPU queue timestamps for the NVIDIA evaluation, edge pass and guide pass. Discard five warmups and report 20 samples. |

The R and G channels encode position. A checker pattern and separate foreground colour reveal stale
pixels and weapon leakage. `holes` counts exposed world pixels with a projected movement over 2% on
either axis. Rays that land behind the weapon are checked separately against the visible contour.
An identical colour code near that contour is possible with 8-bit quantization.

The test verifies a single GPU pipeline and the inputs handed to frame generation. It cannot verify
the game's input hooks, interpolation by DLSS-G, visual acceptance, end-to-end latency or game FPS.
