#!/bin/bash
# Build kernel + in-tree modules + NVIDIA OOT modules (nvmap, nvgpu, ...) with a
# distinct version suffix and stage everything for deployment.
# usage: SRC=<Linux_for_Tegra/source> OUT=<staging dir> [LOCALVERSION=-1021-swap] rebuild.sh
# The kernel must be configured first (make -C kernel ... defconfig) so that
# CONFIG_DMABUF_MOVE_NOTIFY=y is picked up.
set -eo pipefail
: "${SRC:?set SRC to Linux_for_Tegra/source}"
: "${OUT:?set OUT to a staging directory}"
export LOCALVERSION=${LOCALVERSION:--1021-swap}
LOG=$OUT/../build-logs; mkdir -p "$LOG"
cd "$SRC"; unset CROSS_COMPILE

echo "==== build kernel with LOCALVERSION=$LOCALVERSION ===="
make -C kernel -j"$(nproc)" 2>&1 | tee "$LOG/kernel.log"

export KERNEL_HEADERS=$SRC/kernel/kernel-noble kernel_name=noble
echo "==== build NVIDIA OOT modules ===="
make modules -j"$(nproc)" 2>&1 | tee "$LOG/oot.log"

KREL=$(cat kernel/kernel-noble/include/config/kernel.release)
echo "kernelrelease = $KREL"
[ "$KREL" = "6.8.12-1021-tegra" ] && { echo "!! identical to the stock release, refusing to overwrite it"; exit 1; }

echo "==== stage into $OUT ===="
rm -rf "$OUT"; mkdir -p "$OUT"
make -C kernel/kernel-noble INSTALL_MOD_PATH="$OUT" modules_install >/dev/null
INSTALL_MOD_PATH="$OUT" make modules_install >/dev/null
cp kernel/kernel-noble/arch/arm64/boot/Image "$OUT/Image"
rm -f "$OUT/lib/modules/$KREL/build" "$OUT/lib/modules/$KREL/source"
echo "$KREL" > "$OUT/KREL"
du -sh "$OUT/Image" "$OUT/lib/modules/$KREL"
echo "==== DONE ===="
