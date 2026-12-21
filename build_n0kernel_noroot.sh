#!/bin/bash
# 独立编译入口：无 root 标准版
# 产物：N0kernel_<device>_<kernel_tag>_anykernel3.zip
set -e
SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
if [ $# -lt 1 ]; then
  echo "用法: bash $(basename "$0") <cas|cmi|all> [--pack-only] [--local-ak3]"
  exit 1
fi
DEVICE="$1"; shift
cd "$SCRIPT_DIR"
exec bash ./build_n0kernel.sh "$DEVICE" "$@"
