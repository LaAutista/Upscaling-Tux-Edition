#!/usr/bin/env bash
# Builds fence_bridge.exe (Windows x64) on Linux with clang-cl and lld against an xwin sysroot
# (https://github.com/Jake-Shadle/xwin, "xwin splat --use-winsysroot-style").
#   WINSYSROOT=/path/to/winsysroot ./build.sh
set -euo pipefail
here="$(cd -- "$(dirname -- "$(readlink -f -- "$0")")" && pwd)"
sys="${WINSYSROOT:?set WINSYSROOT to the xwin sysroot}"
cppwinrt="$(find "$sys/Windows Kits/10/Include" -maxdepth 2 -type d -name cppwinrt | sort | tail -1)"
cd "$here"
clang-cl --target=x86_64-pc-windows-msvc /winsysroot "$sys" /nologo /std:c++20 /EHsc /O2 /MT /W3 \
  /I "$cppwinrt" fence_bridge.cpp /Fe:fence_bridge.exe -fuse-ld=lld /link d3d11.lib d3d12.lib dxgi.lib dxguid.lib user32.lib
ls -la fence_bridge.exe
