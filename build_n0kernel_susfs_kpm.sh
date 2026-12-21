#!/bin/bash
# 独立编译入口：SukiSU-Ultra susfs+kpm 版（susfs-1.5.5 分支 + susfs-1.5.5.zip + ksu_change.zip + CONFIG_KPM + patch_linux）
# 产物：N0kernel_<device>_(susfs+kpm)sukisu-ultra-v3.2.0_<kernel_tag>_anykernel3.zip
set -e
SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
if [ $# -lt 1 ]; then
  echo "用法: bash $(basename "$0") <cas|cmi|all> [--pack-only] [--local-ak3]"
  exit 1
fi
DEVICE="$1"; shift
cd "$SCRIPT_DIR"
exec bash ./build_n0kernel.sh "$DEVICE" --ksu "$@"
