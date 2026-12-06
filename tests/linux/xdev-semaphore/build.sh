#!/usr/bin/env bash
# Native Linux Vulkan tests (no Wine): a C compiler, the Vulkan headers and the Vulkan loader are all they need.
#   ./build.sh            or, with headers outside the system folders:   VULKAN_HEADERS=<.../include> ./build.sh
set -euo pipefail
cd -- "$(dirname -- "$(readlink -f -- "$0")")"
inc=(); [ -n "${VULKAN_HEADERS:-}" ] && inc=(-I "$VULKAN_HEADERS")
cc -O2 "${inc[@]}" -o xdev_sem xdev_sem.c -lvulkan -lpthread
cc -O2 "${inc[@]}" -o gpu_pair gpu_pair.c -lvulkan -lpthread
