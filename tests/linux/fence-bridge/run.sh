#!/usr/bin/env bash
# Runs fence_bridge.exe under a Proton build, with that build's own DXVK and vkd3d-proton DLLs copied next
# to the exe. Output goes to a file, never a pipe (Wine's services would keep a pipe open and hang the caller).
#   PROTON=<Proton's "files" folder> WINEPREFIX=<a 64-bit prefix> ./run.sh <log file> [fence_bridge options...]
# Without a display of its own it opens a window on yours when --present or --present12 is given;
# "xvfb-run -a -s '-screen 0 1280x800x24' ./run.sh ..." keeps it off the screen.
# WINEDEBUG=+timestamp,warn+vulkan shows Proton's own lines ("resetting semaphore", "wait timed out").
set -uo pipefail
here="$(cd -- "$(dirname -- "$(readlink -f -- "$0")")" && pwd)"
proton="${PROTON:?set PROTON to the files folder of a Proton build}"
: "${WINEPREFIX:?set WINEPREFIX to a 64-bit Wine prefix made by that Proton build}"
log="$(readlink -f -- "${1:?usage: run.sh <log file> [options]}")"; shift
cd "$here"
# Always overwritten: a copy left by a run with another Proton build must not be used.
cp -f "$proton/lib/wine/dxvk/x86_64-windows/"{d3d11,dxgi}.dll . &&
  cp -f "$proton/lib/wine/vkd3d-proton/x86_64-windows/"{d3d12,d3d12core}.dll . || exit 2
WINEPREFIX="$WINEPREFIX" WINEDEBUG="${WINEDEBUG:-fixme-all}" WINEDLLOVERRIDES="d3d11,dxgi,d3d12,d3d12core=n" \
DXVK_LOG_LEVEL=warn DXVK_LOG_PATH=none VKD3D_DEBUG=err \
  timeout "${RUN_TIMEOUT:-900}" "$proton/bin/wine" fence_bridge.exe "$@" > "$log" 2>&1 < /dev/null
code=$?
echo "exit $code  log: $log"
exit $code
