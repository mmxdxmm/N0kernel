#!/bin/bash
# N0kernel 交付物自检：对 build_out/ 与刷机 zip 做"功能真的编进去了"的断言。
#
# 为什么需要它：
#   .config 里写着 =y 不等于 Image 里真的有对应代码（Kconfig 可能被 olddefconfig 改回、
#   LTO 可能把未被引用的对象丢掉、打包可能拿了旧产物）。本脚本直接检查最终 Image 的
#   字符串/符号与 zip 内容，是交付前的最后一道闸。
#
# 用法: bash scripts/verify_delivery.sh <cas|cmi> [--ksu]
# 退出码: 0 全部通过；非 0 表示有断言失败（会逐条打印 FAIL）。

set -u

DEVICE=${1:-}
KSU=0
[ "${2:-}" = "--ksu" ] && KSU=1
case "$DEVICE" in cas|cmi) ;; *) echo "用法: bash scripts/verify_delivery.sh <cas|cmi> [--ksu]"; exit 2;; esac

ROOT=$(cd "$(dirname "$0")/.." && pwd)
SUFFIX=""
[ "$KSU" = "1" ] && SUFFIX="_sukisu-ultra-v3.2.0"
SRCDIR="$ROOT/build_out/${DEVICE}${SUFFIX}"
CFG="$SRCDIR/.config"
IMG="$SRCDIR/Image"
DTB="$SRCDIR/dtb"
# 注意：标准版的 glob "N0kernel_cas_*" 也会匹配到 "N0kernel_cas_sukisu-ultra-*"，
# 必须显式排除，否则会拿 KSU 包去和标准版 build_out 比对（假失败）。
if [ "$KSU" = "1" ]; then
  ZIP=$(ls -1 "$ROOT"/N0kernel_${DEVICE}_sukisu-ultra-*_anykernel3.zip 2>/dev/null | tail -n1)
else
  ZIP=$(ls -1 "$ROOT"/N0kernel_${DEVICE}_*_anykernel3.zip 2>/dev/null | grep -v 'sukisu-ultra' | tail -n1)
fi

fail=0
ok()   { echo "  [ OK ] $*"; }
bad()  { echo "  [FAIL] $*"; fail=1; }

cfg_is() { # cfg_is <symbol> <期望整行>
  grep -qxF "$2" "$CFG" 2>/dev/null && ok "config $1 = $2" || bad "config $1 期望 '$2'"
}

echo "== 1. 构建产物存在性 =="
for f in "$IMG" "$DTB" "$CFG" "$SRCDIR/System.map"; do
  [ -s "$f" ] && ok "存在 $(basename "$f") ($(stat -c%s "$f") bytes)" || bad "缺失或为空: $f"
done
[ -n "${ZIP:-}" ] && [ -s "$ZIP" ] && ok "刷机包 $(basename "$ZIP")" || bad "未找到刷机 zip"

echo "== 2. 内存优化联动（配置 + Image 实体）=="
cfg_is ZRAM 'CONFIG_ZRAM=y'
cfg_is ZRAM_ASYNC_GC 'CONFIG_ZRAM_ASYNC_GC=y'
cfg_is ZRAM_DEF_COMP 'CONFIG_ZRAM_DEF_COMP="lz4"'
cfg_is LRU_GEN 'CONFIG_LRU_GEN=y'
cfg_is LRU_GEN_ENABLED 'CONFIG_LRU_GEN_ENABLED=y'
grep -qxF '# CONFIG_KSM is not set' "$CFG" && ok "KSM 关闭" || bad "KSM 仍开启"
# UKSM 的 Kconfig 依赖 CONFIG_KSM；KSM=n 时符号不可见，.config 里不会有该行，
# 因此判定标准是"不出现 =y"，而不是"必须出现 is not set"。
grep -q '^CONFIG_UKSM=y' "$CFG" && bad "UKSM 仍开启" || ok "UKSM 关闭（KSM=n 使其不可见）"
strings -a "$IMG" | grep -q 'lru_gen' && ok "Image 含 MGLRU 节点名 lru_gen" || bad "Image 未找到 lru_gen"
strings -a "$IMG" | grep -qE 'zmako|zram' && ok "Image 含 zram 后端标识" || bad "Image 未找到 zram 标识"

echo "== 3. 设备硬件栈（按设备）=="
if [ "$DEVICE" = "cas" ]; then
  cfg_is BOARD_CAS 'CONFIG_BOARD_CAS=y'
  cfg_is QPNP_SMB5_CAS 'CONFIG_QPNP_SMB5_CAS=y'
  cfg_is FUEL_GAUGE_BQ28Z610 'CONFIG_FUEL_GAUGE_BQ28Z610=y'
  cfg_is CP_MAX77932 'CONFIG_CP_MAX77932=y'
  for s in bq27z561 smb1398 max77932 idtp9415 rx1619 bq25790; do
    grep -qi "$s" "$SRCDIR/System.map" && ok "System.map 含 $s 符号" || bad "System.map 缺 $s 符号"
  done
else
  cfg_is BOARD_CMI 'CONFIG_BOARD_CMI=y'
  cfg_is FUEL_GAUGE_BQ27Z561 'CONFIG_FUEL_GAUGE_BQ27Z561=y'
fi

# cas_defconfig 已从「cmi 全量展开 + 47 条硬件差异」重建为「vendor/cas 基线 + 作者增强」，
# 这组断言锁住重建后必须存在的系统能力，防止被改回 cmi 底。
if [ "$DEVICE" = "cas" ]; then
  echo "== 3b. cas 系统能力（基线对齐）=="
  # cas 按 vendor/cas 基线重建：SCHED_WALT=y + SCHED_CORE_CTL=y + CPU_ISOLATE=y。
  # 源码树原先只移植了 walt.c/walt.h，缺 isolation 基础设施，已从
  # liyafe1997/kernel_xiaomi_sm8250_mod 移植补齐（见 notes/06）。
  for kv in SCHED_WALT SCHED_CORE_CTL QTI_CPU_ISOLATE_COOLING_DEVICE \
            FAIR_GROUP_SCHED CPU_ISOLATION \
            CPU_BOOST MSM_PERFORMANCE MSM_EVENT_TIMER PSI ARM_CPUIDLE DT_IDLE_STATES \
            DEVFREQ_THERMAL THERMAL_DIMMING REGULATOR_PM8008 \
            ARMV8_DEPRECATED SETEND_EMULATION SWP_EMULATION \
            HARDENED_USERCOPY VMAP_STACK STACKPROTECTOR SLAB_FREELIST_HARDENED \
            AUDIT UTS_NS RSEQ \
            CAMERA_CAS EROFS_FS ZRAM_BACKEND_ZMAKO ZRAM_BACKEND_LZ4KD \
            SMB1398_CHARGER_CAS HZ_250 KERNEL_LZ4; do
    cfg_is "$kv" "CONFIG_${kv}=y"
  done
  # PELT 兼容层与 SCHED_WALT 在 init/Kconfig 中互斥（depends on !SCHED_WALT）。
  grep -q '^CONFIG_PELT_COMPATIBILITY_LAYER=y' "$CFG" && bad "PELT 兼容层与 WALT 同时开启" || ok "PELT 兼容层已关闭（WALT 生效）"
  # WALT 必须是真编译进去的，而不是只在 defconfig 里写 y。
  for sym in sched_isolate_cpu sched_unisolate_cpu sched_unisolate_cpu_unlocked \
             __cpu_isolated_mask walt_rotation_enabled; do
    grep -qw "$sym" "$SRCDIR/System.map" && ok "System.map 含 $sym" || bad "System.map 缺 $sym"
  done
  # 会把所有 usermode helper 强制路由到单一二进制；Android 没有配套 helper，
  # 开启后固件加载（adsp/wlan/bt）会全部失败。
  grep -q '^CONFIG_STATIC_USERMODEHELPER=y' "$CFG" && bad "STATIC_USERMODEHELPER 开启（固件加载会被拦截）" || ok "STATIC_USERMODEHELPER 关闭"
fi

echo "== 4. 内核标识 =="
strings -a "$IMG" | grep -q 'Linux version 4.19.246' && ok "版本串 4.19.246" || bad "版本串不符"
strings -a "$IMG" | grep -q -- '-N0kernel' && ok "LOCALVERSION=-N0kernel" || bad "LOCALVERSION 未生效"
# 本仓库策略：全部驱动内建（MODPOST 0 modules），MODVERSIONS 保持关闭以规避
# MGLRU 改动 struct task_struct 后与厂商 .ko 的 CRC 不匹配问题。
grep -qxF '# CONFIG_MODVERSIONS is not set' "$CFG" && ok "MODVERSIONS 关闭（全内建策略）" || bad "MODVERSIONS 状态与策略不符"
strings -a "$IMG" | grep -q 'SMP PREEMPT' && ok "内核 banner 为 SMP PREEMPT" || bad "内核 banner 异常"

echo "== 5. KSU 形态 =="
if [ "$KSU" = "1" ]; then
  cfg_is KSU 'CONFIG_KSU=y'
  cfg_is KSU_SUSFS 'CONFIG_KSU_SUSFS=y'
  strings -a "$IMG" | grep -q '/data/adb/ksud' && ok "Image 含 KSU 用户态入口 /data/adb/ksud" || bad "Image 缺 KSU 入口（KSU 未真正编入）"
  strings -a "$IMG" | grep -qi 'susfs' && ok "Image 含 susfs 标识" || bad "Image 缺 susfs 标识"
else
  grep -qE '^CONFIG_KSU=y' "$CFG" && bad "无 KSU 形态却开了 CONFIG_KSU" || ok "CONFIG_KSU 未开启"
fi

echo "== 6. 刷机包内容 =="
if [ -n "${ZIP:-}" ] && [ -s "$ZIP" ]; then
  tmp=$(mktemp -d)
  unzip -q "$ZIP" Image dtb anykernel.sh -d "$tmp" 2>/dev/null || bad "zip 解包失败"
  cmp -s "$tmp/Image" "$IMG" && ok "zip 内 Image 与 build_out 一致" || bad "zip 内 Image 与 build_out 不一致"
  cmp -s "$tmp/dtb"   "$DTB" && ok "zip 内 dtb 与 build_out 一致"   || bad "zip 内 dtb 与 build_out 不一致"
  # dtb 必须满足产线规则：FDT 拼接、恰好 3 段、且（若 out/ 存在）与
  # LC_ALL=C cat vendor/qcom/*.dtb 逐字节一致——只查魔数会放过"顺序错误"的陈旧包。
  if python3 - "$tmp/dtb" "$ROOT/out/arch/arm64/boot/dts/vendor/qcom" <<'PYEOF'
import sys, os, glob, struct
blob, ddir = sys.argv[1], sys.argv[2]
b = open(blob, 'rb').read()
i, sizes = 0, []
while i < len(b):
    if b[i:i+4] != b'\xd0\x0d\xfe\xed':
        print('bad-magic'); sys.exit(1)
    if i + 8 > len(b):
        print('truncated'); sys.exit(1)
    sz = struct.unpack('>I', b[i+4:i+8])[0]
    sizes.append(sz); i += sz
if i != len(b) or len(sizes) != 3:
    print('fdt-count=%d tail=%d/%d' % (len(sizes), i, len(b))); sys.exit(1)
files = sorted(glob.glob(os.path.join(ddir, '*.dtb')))
if files:
    exp = b''.join(open(x, 'rb').read() for x in files)
    if exp != b:
        print('order/size differs from vendor rule'); sys.exit(1)
    print('fdt=%d sizes=%s (vendor-rule)' % (len(sizes), sizes))
    sys.exit(0)
# out/ 不存在时的兜底：本源码树 kona 三变体的 FDT 大小序列（kona-v2.1 → kona-v2 → kona）。
# dts 改动导致尺寸变化时，这里需要同步更新——这是"交付期自检"的固化基线。
EXPECTED = [547091, 547087, 540093]
if sizes != EXPECTED:
    print('sizes %s != expected %s' % (sizes, EXPECTED)); sys.exit(1)
print('fdt=%d sizes=%s (pinned)' % (len(sizes), sizes))
sys.exit(0)
PYEOF
  then ok "dtb 为 3 段 FDT，且与 vendor/qcom 产线拼接一致"; else bad "dtb 结构或顺序不符（见上）"; fi
  grep -q "device.name1=${DEVICE}" "$tmp/anykernel.sh" 2>/dev/null && ok "设备名 ${DEVICE}" || bad "anykernel.sh 设备名不符"
  rm -rf "$tmp"
fi

echo
if [ "$fail" = "0" ]; then
  echo "全部断言通过：${DEVICE}${SUFFIX}"
else
  echo "存在失败断言：${DEVICE}${SUFFIX}"
fi
exit "$fail"
