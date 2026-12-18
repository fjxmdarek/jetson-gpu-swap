#!/bin/bash
# Apply the GPU swap patches to an extracted L4T R39.2.1 source tree.
# usage: apply_patches.sh <Linux_for_Tegra/source>
set -euo pipefail
SRC=$(realpath "${1:?usage: $0 <Linux_for_Tegra/source>}")
P=$(cd "$(dirname "$0")/../patches" && pwd)
cd "$SRC"
patch -p1 -N < "$P/0001-nvmap-swap-out-and-swap-in-handles.patch"
patch -p1 -N < "$P/0002-nvgpu-freeze-evict-thaw-vm.patch"
patch -p1 -N -d kernel/kernel-noble < "$P/0003-kernel-defconfig-enable-DMABUF_MOVE_NOTIFY.patch"
echo "patches applied to $SRC"
