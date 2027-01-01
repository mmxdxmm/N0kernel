#!/bin/bash
# 独立编译入口：SukiSU-Ultra susfs 版（无 KPM）
# - susfs-1.5.5 分支 + susfs-1.5.5.zip + ksu_change.zip
# - 显式关闭 CONFIG_KPM，避免无用代码增大内核体积；不注入 KernelPatch
# 产物：N0kernel_<device>_sukisu-ultra-v3.2.0_<kernel_tag>_anykernel3.zip
set -e
SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
if [ $# -lt 1 ]; then
  echo "用法: bash $(basename "$0") <cas|cmi|all> [--pack-only] [--local-ak3]"
  exit 1
fi
DEVICE="$1"; shift
cd "$SCRIPT_DIR"
exec bash ./build_n0kernel.sh "$DEVICE" --ksu-susfs "$@"
