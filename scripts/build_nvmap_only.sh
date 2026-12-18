#!/bin/bash
# Incremental rebuild of the nvidia-oot modules (nvmap.ko) only, after a full
# build with rebuild.sh. The kernel tree must still have the same kernel.release.
# usage: SRC=<Linux_for_Tegra/source> build_nvmap_only.sh
set -eo pipefail
: "${SRC:?set SRC to Linux_for_Tegra/source}"
cd "$SRC"; unset CROSS_COMPILE
echo "kernel.release: $(cat kernel/kernel-noble/include/config/kernel.release)"
make -j"$(nproc)" ARCH=arm64 \
  -C kernel/kernel-noble \
  M="$PWD/nvidia-oot" \
  CONFIG_TEGRA_OOT_MODULE=m \
  srctree.nvidia-oot="$PWD/nvidia-oot" \
  srctree.hwpm="$PWD/hwpm" \
  srctree.nvconftest="$PWD/out/nvidia-conftest" \
  kernel_name=noble system_type=l4t \
  KBUILD_EXTRA_SYMBOLS="$PWD/hwpm/drivers/tegra/hwpm/Module.symvers" \
  modules
modinfo -F vermagic nvidia-oot/drivers/video/tegra/nvmap/nvmap.ko
