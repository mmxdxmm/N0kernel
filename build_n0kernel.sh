#!/bin/bash
# N0kernel 一键编译脚本（匹配「原版 lz4 v1.10.0 + 主线 MGLRU + 关闭 KSM/UKSM」源码仓库）
#
# 本次移植：mm 引入 multi-gen LRU（CONFIG_LRU_GEN，取代 uksm）；
# lib/lz4 保持原版 v1.10.0（含 arm64 NEON 快路径）——升级到 v1.11.1 会造成实机卡死，已回退；
# uksm/ksm 全面关闭；运行时开关切到 /sys/kernel/mm/lru_gen/{enabled,min_ttl_ms}。
#
# 与旧 build.sh / build_test.sh 的关键差异：
#   - 不再 unzip Makefile2.zip/change2.zip：自定义文件已固化进仓库，解压会抹掉 A/B/C/D 的全部修复
#   - KSU 集成沿用原构建命令：下载 kernel/setup.sh → --cleanup → 集成 susfs-1.5.5；
#     fork 三个分支的 REPO_BRANCH 已改为各自分支名（不再依赖不存在的 main）
#   - AnyKernel3 克隆分支 main -> master（仓库默认分支为 master）
#   - KSU 默认关闭（scripts/config -d KSU）；提供三种互不污染的编译形态：
#       * 无 root 标准版：默认（不加 --ksu）
#       * SukiSU-Ultra (susfs+kpm)：--ksu，使用 susfs-1.5.5 分支 + susfs-1.5.5.zip +
#         ksu_change.zip，开启 CONFIG_KPM，打包前用 patch_linux 修补 Image
#       * SukiSU-Ultra (无 susfs/kpm)：--ksu-nogki，使用 nogki 分支，不解压 susfs zip，
#         用 ksu_chang_nogik.zip 修复 throne_tracker.c，显式关闭 CONFIG_KPM/SUSFS，不注入 KernelPatch
#   - 支持 cas / cmi 双设备；每个设备的 KSU 源覆盖独立 setup/cleanup 隔离，产物另存
#     build_out/$DEVICE<后缀>/ 并生成各自命名的刷机 zip
#   - 打包用仓库内 anykernel-$DEVICE/（含定制 anykernel.sh + C 的运行时开关）
#   - boot.img 的 dtb 段按产线规则生成：cat dts/vendor/qcom/*.dtb（对齐 AndroidKernel.mk:211），
#     不再用 find 全树拼接（顺序不可复现，是黑屏/不开机的隐患）
#   - 打包后 verify_pack 自检：zip 内 Image/dtb 必须与 build_out/ 逐字节一致、dtb 必须是合法 FDT
#   - 内存优化联动：zram 默认 lz4 + CONFIG_ZRAM_ASYNC_GC + CONFIG_LRU_GEN 启用、
#     KSM/UKSM 关闭；编译前后各做一次配置自检（verify_memopt_config），不符即拒绝编译
#   - STRICT_WARNINGS=1（默认）：编译日志出现 error/warning 即拒绝打包
#   - zip 名中的版本串默认取编译当天日期 YYYYMMDD（可用 KERNEL_TAG 显式覆盖）
#
# 用法:
#   bash build_n0kernel.sh cas|cmi|all [--ksu | --ksu-nogki] [--pack-only] [--local-ak3]
# 详见 usage()。

set -e
set -o pipefail

ROOT=$PWD
KERNEL_TAG=${KERNEL_TAG:-$(date +%Y%m%d)}
OUT_DIR=${OUT_DIR:-$ROOT}
STRICT_WARNINGS=${STRICT_WARNINGS:-1}
CLANG_URL="https://github.com/mmxdxmm/aosp-clang/releases/download/main-kernel/clang-r547379.tar.gz"
# 国内/受限网络走中转（只影响工具链下载，不影响编译产物）：
#   MIRROR_PREFIX="https://<中转域名>/<你的token>/" bash build_n0kernel.sh cas
# 也可 CLANG_URL_OVERRIDE=<完整URL> 直接指定；CI（境外）默认直连。
MIRROR_PREFIX=${MIRROR_PREFIX:-}
CLANG_URL_OVERRIDE=${CLANG_URL_OVERRIDE:-}

usage() {
  cat <<'EOF'
用法: bash build_n0kernel.sh <cas|cmi|all> [选项]

设备:
  cas          编译 cas (Mi 10 Ultra)
  cmi          编译 cmi (Mi 10 Pro)
  all          一次编译 cas + cmi（每个设备编译后立即另存 build_out/$DEVICE/）

选项:
  --ksu        SukiSU-Ultra (susfs+kpm)：拉取 susfs-1.5.5 分支 + susfs-1.5.5.zip +
               ksu_change.zip，开启 CONFIG_KPM，打包前执行 patch_linux 修补 Image；
               产物命名 N0kernel_<dev>_(susfs+kpm)sukisu-ultra-v3.2.0_<tag>_anykernel3.zip
  --ksu-nogki  SukiSU-Ultra (无 susfs/kpm)：拉取 nogki 分支，不解压 susfs 包，
               仅用 ksu_chang_nogik.zip 覆盖 throne_tracker.c，关闭 CONFIG_KPM/SUSFS；
               产物命名 N0kernel_<dev>_sukisu-ultra-v3.2.0_<tag>_anykernel3.zip
  --pack-only  仅用 build_out/ 下已有 Image+dtb 打包刷机 zip（不编译）
  --local-ak3  跳过 AnyKernel3 clone，直接用仓库内置 anykernel-$DEVICE/ 模板
  -h/--help    显示本帮助

环境变量:
  OUT_DIR             刷机 zip 输出目录（默认=仓库根）
  KERNEL_TAG          zip 名中的版本串（默认=编译当天日期 YYYYMMDD；显式指定可复现旧命名）
  MIRROR_PREFIX       工具链下载中转前缀，形如 https://<中转域名>/<token>/
  CLANG_URL_OVERRIDE  直接指定工具链完整下载 URL（优先级高于 MIRROR_PREFIX）

示例:
  bash build_n0kernel.sh cas                    # 无 root 标准版
  bash build_n0kernel.sh all
  bash build_n0kernel.sh cmi --ksu              # susfs+kpm 版
  bash build_n0kernel.sh cmi --ksu-nogki        # 无 susfs/kpm 版
  bash build_n0kernel.sh cmi --ksu-nogki --local-ak3
  OUT_DIR=/workspace bash build_n0kernel.sh all --pack-only --local-ak3
EOF
}

[ $# -ge 1 ] || { usage; exit 1; }
DEVICE_ARG=$1; shift
KSU=0; KSU_NOGKI=0; PACK_ONLY=0; LOCAL_AK3=0
for arg in "$@"; do
  case "$arg" in
    --ksu)       KSU=1; KSU_NOGKI=0;;
    --ksu-nogki) KSU=1; KSU_NOGKI=1;;
    --pack-only) PACK_ONLY=1;;
    --local-ak3) LOCAL_AK3=1;;
    -h|--help)   usage; exit 0;;
    *) echo "未知参数: $arg"; usage; exit 1;;
  esac
done
case "$DEVICE_ARG" in
  cas|cmi) DEVICES="$DEVICE_ARG";;
  all)     DEVICES="cas cmi";;
  *) echo "未知设备: $DEVICE_ARG"; usage; exit 1;;
esac

# 三种形态产物独立命名/独立目录，绝不互相覆盖：
#   无 root:            N0kernel_<dev>_<tag>_anykernel3.zip
#   susfs+kpm:          N0kernel_<dev>_(susfs+kpm)sukisu-ultra-v3.2.0_<tag>_anykernel3.zip
#   无 susfs/kpm(nogki): N0kernel_<dev>_sukisu-ultra-v3.2.0_<tag>_anykernel3.zip
OUT_SUFFIX=""
KSU_VARIANT=""
if [ "$KSU" = "1" ]; then
  if [ "$KSU_NOGKI" = "1" ]; then
    OUT_SUFFIX="_sukisu-ultra-v3.2.0"
    KSU_VARIANT="sukisu-ultra-nogki"
  else
    OUT_SUFFIX="_(susfs+kpm)sukisu-ultra-v3.2.0"
    KSU_VARIANT="sukisu-ultra-susfskpm"
  fi
fi

# ---------- 工具链：clang/bin/clang 已存在则跳过；否则从 clang.tar.gz 解压 ----------
if [ "$PACK_ONLY" = "1" ]; then
  echo "[toolchain] --pack-only：跳过工具链检查"
else
  if [ -x "$ROOT/clang/bin/clang" ]; then
    echo "[toolchain] clang/bin/clang 已存在，跳过下载与解压"
  else
    if [ ! -f "$ROOT/clang.tar.gz" ]; then
      CLANG_DL_URL="${CLANG_URL_OVERRIDE:-${MIRROR_PREFIX}${CLANG_URL}}"
      echo "[toolchain] 下载 clang.tar.gz ..."
      echo "[toolchain] URL: $CLANG_DL_URL"
      wget -c -nv -O clang.tar.gz "$CLANG_DL_URL" || { echo "工具链下载失败"; rm -f clang.tar.gz; exit 1; }
    fi
    echo "[toolchain] 解压 clang.tar.gz -> clang/"
    mkdir -p clang
    # 个别 clang 发行包内含 lldb 目录重命名，tar 会报非致命告警；
    # 以 clang/bin/clang 是否可执行为最终判据（紧随其后的 -x 检查）。
    tar -xf clang.tar.gz -C clang || true
  fi
  [ -x "$ROOT/clang/bin/clang" ] || { echo "clang/bin/clang 仍缺失"; exit 1; }
  export PATH="$ROOT/clang/bin:/usr/lib/ccache:$PATH"
  export CCACHE_DIR="$HOME/.cache/ccache_mikernel"
  export CC="ccache clang -ffunction-sections -fdata-sections"
  export CXX="ccache clang++ -ffunction-sections -fdata-sections"
fi

# ---------- 编译参数（与 handoff_D 2.1 / 旧 build_test.sh:67-69 逐字一致）----------
MAKE_ARGS="ARCH=arm64 SUBARCH=arm64 O=out LLVM=1 CROSS_COMPILE=aarch64-linux-gnu- CROSS_COMPILE_ARM32=arm-linux-gnueabi- CROSS_COMPILE_COMPAT=arm-linux-gnueabi- CLANG_TRIPLE=aarch64-linux-gnu-"
CFLAGS="--target=aarch64-linux-gnu -O2 -march=armv8.2-a+lse+crypto+dotprod -mcpu=cortex-a77 -flto=thin -Wno-error"
LDFLAGS="-Wl,--gc-sections --strip-debug"

# ---------- scripts/config 追加项（build_test.sh:158-196 原样，勿删 ZMAKO 后端）----------
apply_config_extras() {
  scripts/config --file out/.config \
    -e LTO_CLANG \
    -e CONFIG_KALLSYMS_ALL \
    -e CONFIG_LD_DEAD_CODE_DATA_ELIMINATION \
    -e CONFIG_MODULES \
    -d CONFIG_KPROBES \
    -e CONFIG_MODULE_FORCE_LOAD \
    -e CONFIG_MODULE_UNLOAD \
    -e CONFIG_MODULE_FORCE_UNLOAD \
    -d CONFIG_MODVERSIONS \
    -d CONFIG_MODULE_SRCVERSION_ALL \
    -d CONFIG_MODULE_SIG \
    -e CONFIG_MODULE_COMPRESS \
    -e CONFIG_MODULE_COMPRESS_GZIP \
    -d CONFIG_MODULE_COMPRESS_XZ \
    -d CONFIG_TRIM_UNUSED_KSYMS \
    -d CONFIG_TEST_ASYNC_DRIVER_PROBE \
    -d CONFIG_MTD_TESTS \
    -d CONFIG_I2C_STUB \
    -d CONFIG_SPI_LOOPBACK_TEST \
    -d CONFIG_RTL8192U \
    -d CONFIG_RTLLIB \
    -d CONFIG_RTL8723BS \
    -d CONFIG_R8188EU \
    -d CONFIG_88EU_AP_MODE \
    -d CONFIG_LTE_GDM724X \
    -d CONFIG_CRYPTO_TEST \
    -d CONFIG_ARM64_RELOC_TEST \
    -d CONFIG_LIB80211_DEBUG \
    -e CONFIG_ZRAM_BACKEND_LZ4KD \
    -e CONFIG_ZRAM_BACKEND_LZ4K_OPLUS \
    -e CONFIG_CRYPTO_LZ4KD \
    -e CONFIG_CRYPTO_LZ4K_OPLUS \
    -e CONFIG_LZ4KD_COMPRESS \
    -e CONFIG_LZ4KD_DECOMPRESS \
    -e CONFIG_ZRAM_BACKEND_ZMAKO \
    -e CONFIG_ZRAM_BACKEND_ZMAKO_H \
    -d CONFIG_KSM \
    -d CONFIG_UKSM \
    -e CONFIG_LRU_GEN \
    -e CONFIG_LRU_GEN_ENABLED
}

# ---------- KSU 集成（--ksu 时）----------
# 为什么必须覆盖 ksu_change.zip：
#   上游 SukiSU-Ultra 的 KernelSU/kernel/throne_tracker.c 在 iterate_dir() 的
#   actor 回调（持目录锁、GFP_ATOMIC 上下文）里直接调用 kern_path()/vfs_getattr()，
#   二者是可能睡眠的 VFS 操作。安装新应用时 KSU 的 throne_tracker 线程扫描
#   /data/user_de 会与 installd 的目录操作死锁，表现为「安装新应用卡死」。
#   补丁把包名先存进链表，等 iterate_dir 返回、filp_close 之后再统一做路径查找。
#   该补丁必须在拉取 KSU 源码「之后」覆盖，否则会被上游源码冲掉。
KSU_OVERLAY_LIST="$ROOT/.ksu_overlay_files"
KSU_BASELINE="$ROOT/.ksu_baseline_modified"
KSU_NOW="$ROOT/.ksu_now_modified"
KSU_BACKUP_DIR="$ROOT/.ksu_backup"
KSU_REPO="mmxdxmm/SukiSU-Ultra"
# 按编译形态选择 SukiSU-Ultra 分支与补丁覆盖：
#   --ksu       -> susfs-1.5.5 分支 + susfs-1.5.5.zip + ksu_change.zip（带 SUSFS/KPM）
#   --ksu-nogki -> nogki 分支，仅 ksu_chang_nogik.zip 修 throne_tracker.c（无 SUSFS/KPM）
KSU_BRANCH="susfs-1.5.5"
KSU_CHANGE_ZIP="ksu_change.zip"
KSU_HAS_SUSFS=1
KSU_ENABLE_KPM=1
if [ "$KSU_NOGKI" = "1" ]; then
  KSU_BRANCH="nogki"
  KSU_CHANGE_ZIP="ksu_chang_nogik.zip"
  KSU_HAS_SUSFS=0
  KSU_ENABLE_KPM=0
fi
KSU_BUILD_DESC="$KSU_BRANCH"
[ "$KSU_HAS_SUSFS" = "1" ] && KSU_BUILD_DESC="$KSU_BRANCH + susfs-1.5.5.zip (susfs+kpm)" || \
  KSU_BUILD_DESC="$KSU_BRANCH (no susfs/kpm)"
# 与分支对应的集成入口
KSU_SETUP_URL="https://raw.githubusercontent.com/mmxdxmm/SukiSU-Ultra/${KSU_BRANCH}/kernel/setup.sh"

# susfs-1.5.5.zip 内含整份 include/linux/sched.h；--ksu 时 unzip -o 会覆盖掉
# MGLRU 的 struct task_struct::in_lru_fault 字段，而 mm_inline.h 的
# lru_gen_in_fault() 在 CONFIG_LRU_GEN 下仍引用它，mm/page_alloc.c 会直接
# 报 "no member named 'in_lru_fault' in 'struct task_struct'"。
# 覆盖后幂等补回，同时保留 SUSFS 自己的 ANDROID_KABI/KSU 字段。
restore_mglru_sched_field() {
  local h="$ROOT/include/linux/sched.h"
  python3 "$ROOT/scripts/restore_mglru_sched_field.py" "$h" || {
    echo "[MGLRU] 无法补回 sched.h 的 in_lru_fault 字段，拒绝编译"; exit 1; }
  grep -q 'in_lru_fault' "$h" || {
    echo "[MGLRU] 补回后校验仍失败，拒绝编译"; exit 1; }
}

# susfs-1.5.5.zip 的整份 include/linux/sched.h 还会抹掉 SoftSMT 的
# softsmt_sibling / softsmt_flags 字段（kernel/sched/softsmt.c 直接引用，
# 丢失后报 no member named 'softsmt_sibling'）。解包后必须幂等补回。
restore_softsmt_sched_field() {
  local h="$ROOT/include/linux/sched.h"
  python3 "$ROOT/scripts/restore_softsmt_sched_fields.py" "$h" || {
    echo "[SOFTSMT] 无法补回 sched.h 的 softsmt_* 字段，拒绝编译"; exit 1; }
  grep -q 'softsmt_sibling' "$h" || {
    echo "[SOFTSMT] 补回后校验仍失败，拒绝编译"; exit 1; }
}

# susfs-1.5.5.zip 的 include/linux/sched.h 是整份文件，覆盖后除 MGLRU 字段外，
# 本项目新增的 sched_isolate_* 声明也会一并丢失，导致 WALT 下 core_ctl.c /
# cpu_isolate.c 报 implicit declaration。这里幂等补回声明块。
ensure_sched_isolate_decls() {
  local h="$ROOT/include/linux/sched.h"
  grep -q 'sched_isolate_count' "$h" && return 0
  python3 - "$h" <<'PY' || {
import sys

path = sys.argv[1]
src = open(path).read()
anchor = "extern void scheduler_tick(void);"
block = """#ifdef CONFIG_HOTPLUG_CPU
extern int sched_isolate_count(const cpumask_t *mask, bool include_offline);
extern int sched_isolate_cpu(int cpu);
extern int sched_unisolate_cpu(int cpu);
extern int sched_unisolate_cpu_unlocked(int cpu);
#else
static inline int sched_isolate_count(const cpumask_t *mask,
				      bool include_offline)
{
	cpumask_t count_mask;

	if (include_offline)
		cpumask_andnot(&count_mask, mask, cpu_online_mask);
	else
		return 0;

	return cpumask_weight(&count_mask);
}

static inline int sched_isolate_cpu(int cpu)
{
	return 0;
}

static inline int sched_unisolate_cpu(int cpu)
{
	return 0;
}

static inline int sched_unisolate_cpu_unlocked(int cpu)
{
	return 0;
}
#endif

"""
if anchor not in src:
    sys.exit(1)
if "sched_isolate_count" not in src:
    src = src.replace(anchor, block + anchor, 1)
    open(path, "w").write(src)
PY
    echo "[WALT] 无法补回 sched.h 的 isolate 声明，拒绝编译"; exit 1; }
  grep -q 'sched_isolate_count' "$h" || {
    echo "[WALT] 补回后校验仍失败，拒绝编译"; exit 1; }
}

restore_std_kallsyms_layout() {
  # 与 KernelPatch kptools 兼容的标准 4.19 kallsyms 表项宽度：
  #   kernel/kallsyms.c  : unsigned long kallsyms_num_syms / kallsyms_markers[]
  #   scripts/kallsyms.c : PTR (arm64 8 字节) 输出
  # susfs-1.5.5.zip 内含改用 4 字节 .long 的旧 kernel/kallsyms.c，覆盖后必须恢复。
  python3 - "$ROOT/kernel/kallsyms.c" "$ROOT/scripts/kallsyms.c" <<'PY' || {
import sys

kpath, spath = sys.argv[1], sys.argv[2]
ksrc = open(kpath).read()
ksrc = ksrc.replace("extern const unsigned int kallsyms_num_syms",
                    "extern const unsigned long kallsyms_num_syms")
ksrc = ksrc.replace("extern const unsigned int kallsyms_markers[] __weak;",
                    "extern const unsigned long kallsyms_markers[] __weak;")
open(kpath, "w").write(ksrc)

ssrc = open(spath).read()
ssrc = ssrc.replace('printf("\\t.long\\t%u\\n", table_cnt);',
                    'printf("\\tPTR\\t%u\\n", table_cnt);')
ssrc = ssrc.replace('printf("\\t.long\\t%u\\n", markers[i]);',
                    'printf("\\tPTR\\t%d\\n", markers[i]);')
open(spath, "w").write(ssrc)

assert "extern const unsigned long kallsyms_num_syms" in open(kpath).read()
assert "extern const unsigned long kallsyms_markers[] __weak;" in open(kpath).read()
assert 'printf("\\tPTR\\t%u\\n", table_cnt);' in open(spath).read()
assert 'printf("\\tPTR\\t%d\\n", markers[i]);' in open(spath).read()
PY
    echo "[verify] 无法恢复标准 4.19 kallsyms 表布局，KernelPatch 将无法解析 Image"; exit 1; }
  echo "[verify] kallsyms 表布局 OK（标准 4.19 8 字节表项，KernelPatch 兼容）"
}

setup_ksu() {
  echo "[KSU] 集成 $KSU_REPO ($KSU_BUILD_DESC)"
  # 记录集成前已修改的已跟踪文件：cleanup 时只还原「集成期间新产生」的改动，
  # 不碰用户在编译前自己的未提交改动（例如刚改过的本脚本）。
  git -C "$ROOT" diff --name-only 2>/dev/null | sort > "$KSU_BASELINE" || : > "$KSU_BASELINE"
  # 整份覆盖文件（susfs 的 sched.h 等）在编译后既要清掉覆盖内容，
  # 又不能丢编译前的工作区改动。先把基线文件逐份备份，cleanup 时原样恢复。
  rm -rf "$KSU_BACKUP_DIR"
  mkdir -p "$KSU_BACKUP_DIR"
  while IFS= read -r f; do
    [ -z "$f" ] && continue
    [ -f "$ROOT/$f" ] || continue
    mkdir -p "$KSU_BACKUP_DIR/$(dirname "$f")"
    cp -a "$ROOT/$f" "$KSU_BACKUP_DIR/$f" || {
      echo "[KSU] 备份基线文件失败：$f"; exit 1; }
  done < "$KSU_BASELINE"
  # 1) 沿用原构建命令：wget/curl setup.sh → --cleanup → 集成 $KSU_BRANCH
  local setup_sh="$ROOT/.ksu_setup.sh"
  local setup_url="${MIRROR_PREFIX}${KSU_SETUP_URL}"
  echo "[KSU] 下载 ${setup_url}"
  if ! curl -LSsf "$setup_url" -o "$setup_sh"; then
    wget -qO "$setup_sh" "$setup_url" || { echo "[KSU] setup.sh 下载失败"; exit 1; }
  fi
  [ -s "$setup_sh" ] || { echo "[KSU] setup.sh 内容为空"; exit 1; }
  # setup.sh 里的 clone URL 写死直连；配了中转前缀时同步替换，其余流程保持原样
  local ksu_clone_url="https://github.com/${KSU_REPO}.git"
  [ -n "$MIRROR_PREFIX" ] && ksu_clone_url="${MIRROR_PREFIX}${ksu_clone_url}"
  sed -i "s|https://github.com/mmxdxmm/SukiSU-Ultra|${ksu_clone_url}|g" "$setup_sh"
  # 原命令所在的 if 块没有 set -e：干净仓库上 --cleanup 会因首个 [ -L ] 为假
  # 提前退出，这里保持同样的「失败也继续」语义
  ( cd "$ROOT" && bash "$setup_sh" --cleanup ) || true
  ( cd "$ROOT" && bash "$setup_sh" "$KSU_BRANCH" ) || {
    echo "[KSU] setup.sh 集成失败（$KSU_BRANCH）"; exit 1; }
  rm -f "$setup_sh"
  [ -f "$ROOT/KernelSU/kernel/Kconfig" ] || { echo "[KSU] KernelSU/kernel 不完整"; exit 1; }

  # 1b) 校验 versionCode 基准与分支：fork 三个分支 REPO_BRANCH 已分别改为
  #     nogki / susfs-1.5.5 / susfs-1.5.7，不允许回落到 main。
  local repo_branch ksu_count
  repo_branch=$(sed -n 's/^REPO_BRANCH := //p' "$ROOT/KernelSU/kernel/Makefile" | head -1)
  echo "[KSU] kernel/Makefile REPO_BRANCH = ${repo_branch}"
  [ "$repo_branch" = "$KSU_BRANCH" ] || {
    echo "[KSU] REPO_BRANCH=\"${repo_branch}\" 不是 ${KSU_BRANCH}，拒绝编译"; exit 1; }
  ksu_count=$(git -C "$ROOT/KernelSU" rev-list --count "$repo_branch" 2>/dev/null || echo 0)
  echo "[KSU] versionCode = 10000 + ${ksu_count} + 700 = $((10000 + ksu_count + 700))"
  [ "$ksu_count" -ge 1500 ] || {
    echo "[KSU] commit 计数异常（${ksu_count}），versionCode 会低于管理器门槛，拒绝编译"; exit 1; }
  # 2) Kconfig / Makefile（幂等；Makefile 已被改为 obj-$(CONFIG_KSU) += kernelsu/）
  grep -q 'drivers/kernelsu/Kconfig' "$ROOT/drivers/Kconfig" || \
    sed -i "/endmenu/i\source \"drivers/kernelsu/Kconfig\"" "$ROOT/drivers/Kconfig"
  grep -q 'kernelsu/' "$ROOT/drivers/Makefile" || \
    printf '\nobj-$(CONFIG_KSU) += kernelsu/\n' >> "$ROOT/drivers/Makefile"
  # 3) 源码覆盖：仅 susfs+kpm 形态解压 susfs-1.5.5.zip；nogki 形态保持内核源码原样
  : > "$KSU_OVERLAY_LIST"
  if [ "$KSU_HAS_SUSFS" = "1" ]; then
    unzip -Z1 "$ROOT/susfs-1.5.5.zip" | grep -v '/$' >> "$KSU_OVERLAY_LIST"
    unzip -o -q "$ROOT/susfs-1.5.5.zip" -d "$ROOT"
    # susfs 覆盖了 include/linux/sched.h，必须补回 MGLRU/SoftSMT/WALT 字段
    restore_mglru_sched_field
    ensure_sched_isolate_decls
    restore_softsmt_sched_field
  else
    echo "[KSU] nogki 形态：略过 susfs-1.5.5.zip 解压与 sched.h python 补丁"
  fi
  # susfs zip 内的 kernel/kallsyms.c 会破坏 KernelPatch 兼容，统一恢复标准布局
  restore_std_kallsyms_layout
  # 4) 关键：用 ksu_change.zip / ksu_chang_nogik.zip 修复「安装新应用卡死」VFS 死锁
  unzip -Z1 "$ROOT/$KSU_CHANGE_ZIP" | grep -v '/$' >> "$KSU_OVERLAY_LIST"
  unzip -o -q "$ROOT/$KSU_CHANGE_ZIP" -d "$ROOT"
  grep -q "pkg_name_node" "$ROOT/KernelSU/kernel/throne_tracker.c" || {
    echo "[KSU] $KSU_CHANGE_ZIP 未生效（throne_tracker.c 仍是上游版），拒绝编译"; exit 1; }
  echo "[KSU] $KSU_CHANGE_ZIP 已应用 throne_tracker.c VFS 死锁修复"
  # 5) 旧脚本同款：去掉 KSU 对 OVERLAY_FS 的 select，避免与本机 overlayfs 冲突
  sed -i '/config KSU/,/help/{/select OVERLAY_FS/d}' "$ROOT/arch/arm64/Kconfig"
}

cleanup_ksu() {
  echo "[KSU] 还原集成期的临时改动（保持源码仓库干净）"
  sed -i '/source "drivers\/kernelsu\/Kconfig"/d' "$ROOT/drivers/Kconfig" 2>/dev/null || true
  # 优先用集成前的备份恢复；没有备份才退回 git checkout。
  restore_ksu_file() {
    local f="$1"
    [ -n "$f" ] || return 0
    if [ -f "$KSU_BACKUP_DIR/$f" ]; then
      cp -a "$KSU_BACKUP_DIR/$f" "$ROOT/$f" 2>/dev/null || true
    elif git -C "$ROOT" ls-files --error-unmatch "$f" >/dev/null 2>&1; then
      git -C "$ROOT" checkout -- "$f" 2>/dev/null || true
    else
      rm -f "$ROOT/$f"
    fi
  }
  if git -C "$ROOT" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    restore_ksu_file arch/arm64/Kconfig
    restore_ksu_file drivers/Makefile
    # 兜底：还原集成期间「新产生」的已跟踪文件改动。
    # KSU 构建除 susfs zip 覆盖外，还会自动给 fs/internal.h 加 path_umount() 声明
    # （4.19 未导出该函数，KSU 需要），这类文件不在 zip 清单里，必须靠 diff 基线兜住。
    git -C "$ROOT" diff --name-only 2>/dev/null | sort > "$KSU_NOW" || : > "$KSU_NOW"
    [ -f "$KSU_BASELINE" ] || : > "$KSU_BASELINE"
    comm -23 "$KSU_NOW" "$KSU_BASELINE" 2>/dev/null | while IFS= read -r f; do
      [ -z "$f" ] && continue
      git -C "$ROOT" checkout -- "$f" 2>/dev/null || true
    done
    if [ -f "$KSU_OVERLAY_LIST" ]; then
      while IFS= read -r f; do
        restore_ksu_file "$f"
      done < "$KSU_OVERLAY_LIST"
    fi
  else
    echo "[KSU] 警告：当前目录不是 git 仓库，susfs 覆盖的文件无法自动还原，请手动检查"
  fi
  rm -f "$KSU_OVERLAY_LIST" "$KSU_BASELINE" "$KSU_NOW"
  rm -rf "$KSU_BACKUP_DIR"
  rm -rf "$ROOT/KernelSU"     # 彻底删除，保证下一个设备/下一形态重新干净 clone
  ln -sfn ../KernelSU/kernel "$ROOT/drivers/kernelsu"  # 保持仓库内已跟踪的软链原状
}

# ---------- 内存优化特性：配置联动 + 编译前后自检 ----------
# 本仓库已移植：zram 异步 GC（CONFIG_ZRAM_ASYNC_GC）、默认压缩器 lz4、
# lz4/zstd 后端。以下函数保证「改了源码也必须真的编进去」。
apply_memopt_config() {
  scripts/config --file out/.config \
    -e CONFIG_ZRAM \
    -e CONFIG_ZRAM_BACKEND_LZ4 \
    -e CONFIG_ZRAM_BACKEND_ZSTD \
    -e CONFIG_ZRAM_ASYNC_GC \
    -d CONFIG_ZRAM_DEF_COMP_LZORLE \
    -d CONFIG_ZRAM_DEF_COMP_LZO \
    -d CONFIG_ZRAM_DEF_COMP_LZ4HC \
    -d CONFIG_ZRAM_DEF_COMP_LZ4K \
    -d CONFIG_ZRAM_DEF_COMP_LZ4K_OPLUS \
    -d CONFIG_ZRAM_DEF_COMP_LZ4KD \
    -d CONFIG_ZRAM_DEF_COMP_ZSTD \
    -d CONFIG_ZRAM_DEF_COMP_DEFLATE \
    -d CONFIG_ZRAM_DEF_COMP_842 \
    -d CONFIG_ZRAM_DEF_COMP_ZMAKO \
    -d CONFIG_ZRAM_DEF_COMP_ZMAKO_H \
    -e CONFIG_ZRAM_DEF_COMP_LZ4 \
    -e CONFIG_LRU_GEN \
    -e CONFIG_LRU_GEN_ENABLED \
    --set-str CONFIG_ZRAM_DEF_COMP lz4
}

verify_memopt_config() {
  local cfg=out/.config
  local bad=0
  local line
  # 自检证据同时落到 build_<device>.log，便于随包追溯
  vlog() { echo "$@" | tee -a "${BUILD_LOG:-/dev/null}"; }
  while IFS= read -r line; do
    case "$line" in ''|'#'*) continue;; esac
    if ! grep -qxF "$line" "$cfg"; then
      vlog "[verify] 配置不符: $line"
      bad=1
    fi
  done <<'MEMOPT_CFG'
CONFIG_ZRAM=y
CONFIG_ZRAM_ASYNC_GC=y
CONFIG_ZRAM_BACKEND_LZ4=y
CONFIG_ZRAM_BACKEND_ZSTD=y
CONFIG_ZRAM_DEF_COMP_LZ4=y
CONFIG_ZRAM_DEF_COMP="lz4"
CONFIG_LRU_GEN=y
CONFIG_LRU_GEN_ENABLED=y
CONFIG_LZ4_COMPRESS=y
CONFIG_LZ4_DECOMPRESS=y
CONFIG_ZSTD_COMPRESS=y
CONFIG_ZSTD_DECOMPRESS=y
MEMOPT_CFG
  # KSM/UKSM 必须关闭（.config 中不允许出现 =y）
  if grep -qE '^CONFIG_(KSM|UKSM)=y' "$cfg"; then
    vlog "[verify] CONFIG_KSM / CONFIG_UKSM 仍处于开启状态（MGLRU 已取代 uksm）"
    bad=1
  fi
  if [ "$bad" != "0" ]; then
    vlog "[verify] 内存优化配置未生效，拒绝继续编译（检查 defconfig / Kconfig / scripts/config）"
    exit 1
  fi
  vlog "[verify] 内存优化配置 OK：lz4=zram 默认, async_gc=y, MGLRU=y, KSM/UKSM=off"
}

verify_source_markers() {
  grep -q 'config ZRAM_ASYNC_GC' drivers/block/zram/Kconfig || {
    echo "[verify] 源码缺少 CONFIG_ZRAM_ASYNC_GC，疑似拉错分支/旧源码"; exit 1; }
  grep -q 'zram_gc_work' drivers/block/zram/zram_drv.c || {
    echo "[verify] 源码缺少 zram 异步 GC 实现"; exit 1; }
  grep -q 'config LRU_GEN' mm/Kconfig || {
    echo "[verify] 源码缺少 CONFIG_LRU_GEN（MGLRU 未移植）"; exit 1; }
  grep -q 'lru_gen_age_node' mm/vmscan.c || {
    echo "[verify] 源码缺少 MGLRU aging 实现"; exit 1; }
  # KSU/susfs 覆盖 sched.h 会冲掉该字段；编译前显式拦截，避免编译到一半才报错
  grep -q 'in_lru_fault' include/linux/sched.h || {
    echo "[verify] sched.h 缺少 CONFIG_LRU_GEN 的 in_lru_fault 字段（KSU/susfs 覆盖会冲掉）"; exit 1; }
  grep -qE 'LZ4_VERSION_MINOR[[:space:]]+10' lib/lz4/lz4.h || {
    echo "[verify] lib/lz4 不是原版 v1.10.0"; exit 1; }
  grep -q 'lz4accel.o' lib/lz4/Makefile || {
    echo "[verify] lib/lz4/Makefile 未启用 arm64 NEON 快路径"; exit 1; }
  local d
  for d in $DEVICES; do
    grep -q 'CONFIG_ZRAM_DEF_COMP="lz4"' "arch/arm64/configs/${d}_defconfig" || {
      echo "[verify] ${d}_defconfig 默认压缩器不是 lz4"; exit 1; }
    grep -q '^CONFIG_LRU_GEN=y' "arch/arm64/configs/${d}_defconfig" || {
      echo "[verify] ${d}_defconfig 未启用 MGLRU"; exit 1; }
    grep -q '^# CONFIG_KSM is not set' "arch/arm64/configs/${d}_defconfig" || {
      echo "[verify] ${d}_defconfig 未关闭 KSM"; exit 1; }
    # UKSM 的 Kconfig 依赖 CONFIG_KSM；KSM=n 时该符号不可见，defconfig 里
    # 不会有 "# CONFIG_UKSM is not set" 这一行。判定标准是"不出现 =y"。
    if grep -q '^CONFIG_UKSM=y' "arch/arm64/configs/${d}_defconfig"; then
      echo "[verify] ${d}_defconfig 仍开启 UKSM"; exit 1; fi
    grep -q 'lru_gen/enabled' "anykernel-${d}/ramdisk/n0kernel/n0kernel-tune.sh" || {
      echo "[verify] anykernel-${d} 运行时未联动 MGLRU"; exit 1; }
  done
  echo "[verify] 源码标记 OK（原版 lz4 1.10.0 + NEON + MGLRU + KSM/UKSM 关闭 + 双设备联动）"
}

summarize_build_log() {
  local log=$1
  [ -f "$log" ] || return 0
  local nerr nwarn
  # 只认编译器/链接器诊断，不把 git/curl/fetch-pack 的网络噪声当编译错误。
  # KSU 的 Kbuild 会在编译期间执行 git 取版本号，网络抖动会输出
  # "error: RPC failed; curl 56 ..."；旧版宽松的 'error:' 匹配会把它计为
  # 编译错误并拒绝打包（编译本体其实是成功的）。
  # 匹配形态：path.c:12:34: error: / clang: error: / make[2]: *** Error 1
  local DIAG_ERR='(^|[[:space:]])[^[:space:]]+\.(c|h|cc|cpp|C|S|s|o|ld):[0-9]+(:[0-9]+)?:[[:space:]]*error:|(^|[[:space:]])(clang|clang\+\+|gcc|cc|ld|ld\.lld|lld|collect2|as|ar|objcopy):[[:space:]]*error:|Error [0-9]+'
  local DIAG_WARN='(^|[[:space:]])[^[:space:]]+\.(c|h|cc|cpp|C|S|s|o):[0-9]+(:[0-9]+)?:[[:space:]]*warning:|(^|[[:space:]])(clang|clang\+\+|gcc|cc|ld|ld\.lld|lld|collect2):[[:space:]]*warning:'
  nerr=$(grep -ciE "$DIAG_ERR" "$log" || true)
  nwarn=$(grep -ciE "$DIAG_WARN" "$log" || true)
  echo "[build] 日志统计: $log"
  echo "  error   : $nerr"
  echo "  warning : $nwarn"
  if [ "$STRICT_WARNINGS" = "1" ]; then
    [ "$nerr" = "0" ] || { echo "[build] 编译日志存在 error，拒绝打包"; exit 1; }
    [ "$nwarn" = "0" ] || { echo "[build] 编译日志存在 warning，拒绝打包（STRICT_WARNINGS=1）"; exit 1; }
  fi
}

apply_ksu_switch() {
  if [ "$KSU" = "1" ]; then
    if [ "$KSU_NOGKI" = "1" ]; then
      # nogki 形态：只启用 KSU；显式关闭 KPM，不开启任何 SUSFS 选项
      # （nogki 分支 Kconfig 也没有 SUSFS/KPM 以外相关项，避免增加冗余代码与
      #   olddefconfig 出现不存在的选项）
      scripts/config --file out/.config \
        -e KSU \
        -d CONFIG_KPM
    else
      # susfs+kpm 形态
      scripts/config --file out/.config \
        -e KSU \
        -e KSU_SUSFS \
        -e KSU_SUSFS_SUS_OVERLAYFS \
        -e CONFIG_KSU_SUSFS_SUS_SU \
        -e CONFIG_KPM
    fi
  else
    scripts/config --file out/.config \
      -d KSU \
      -d CONFIG_KPM
  fi
}

verify_ksu_variant_config() {
  local cfg=out/.config
  if [ "$KSU" != "1" ]; then
    if grep -q '^CONFIG_KSU=y' "$cfg"; then
      echo "[verify] 无 root 版不应启用 CONFIG_KSU"; exit 1
    fi
    echo "[verify] 无 root 形态配置 OK：KSU/KPM/SUSFS 关闭"
    return 0
  fi
  grep -qx 'CONFIG_KSU=y' "$cfg" || {
    echo "[verify] CONFIG_KSU=y 未生效"; exit 1; }
  if [ "$KSU_NOGKI" = "1" ]; then
    if grep -q '^CONFIG_KPM=y' "$cfg"; then
      echo "[verify] nogki 形态不应开启 CONFIG_KPM"; exit 1
    fi
    if grep -q '^CONFIG_KSU_SUSFS.*=y' "$cfg"; then
      echo "[verify] nogki 形态不应开启任何 CONFIG_KSU_SUSFS* 选项"; exit 1
    fi
    echo "[verify] nogki 形态配置 OK：KSU=y, CONFIG_KPM=n, SUSFS=n"
  else
    grep -qx 'CONFIG_KPM=y' "$cfg" || {
      echo "[verify] susfs+kpm 形态缺少 CONFIG_KPM=y"; exit 1; }
    grep -qx 'CONFIG_KSU_SUSFS=y' "$cfg" || {
      echo "[verify] susfs+kpm 形态缺少 CONFIG_KSU_SUSFS=y"; exit 1; }
    echo "[verify] susfs+kpm 形态配置 OK：KSU=y, CONFIG_KSU_SUSFS=y, CONFIG_KPM=y"
  fi
}

# ---------- KernelPatch 修补 Image（--ksu 时，打包前把 kpimg 注入 Image）----------
# 对应常见流程：
#   cd out/arch/arm64/boot/ && wget .../v0.12.0/patch_linux && ./patch_linux
#   mv oImage Image
# patch_linux 内嵌 kptools + 剪裁版 kpimg，负责注入 KernelPatch 与 SukiSU KPM 接口。
KERNELPATCH_URL="https://github.com/mmxdxmm/SukiSU_KernelPatch_patch/releases/download/v0.12.0/patch_linux"
patch_kernel_image() {
  local bootdir="$ROOT/out/arch/arm64/boot"
  local patch_bin="$bootdir/patch_linux"
  echo "[KernelPatch] 下载并执行 patch_linux（v0.12.0）修补 Image"
  rm -f "$patch_bin" "$bootdir/oImage"
  if ! wget -q --tries=3 --timeout=30 -O "$patch_bin" "$KERNELPATCH_URL"; then
    echo "[KernelPatch] patch_linux 下载失败: $KERNELPATCH_URL"; exit 1
  fi
  chmod +x "$patch_bin"
  ( cd "$bootdir" && ./patch_linux ) || {
    echo "[KernelPatch] patch_linux 执行失败"; exit 1; }
  [ -s "$bootdir/oImage" ] || {
    echo "[KernelPatch] 未生成 oImage，Image 修补失败"; exit 1; }
  mv -f "$bootdir/oImage" "$bootdir/Image"
  rm -f "$patch_bin"
  echo "[KernelPatch] Image 修补完成（已注入 kpimg / SukiSU KPM）"
}

# ---------- 打包：对应设备的 anykernel.sh + Image + dtb ----------
pack_device() {
  local DEVICE=$1
  local STAGE="$ROOT/anykernel"
  local SRCDIR="$ROOT/build_out/${DEVICE}${OUT_SUFFIX}"
  local OUTNAME="N0kernel_${DEVICE}${OUT_SUFFIX}_${KERNEL_TAG}_anykernel3.zip"
  echo "[pack:$DEVICE] 准备 AnyKernel3 目录"
  rm -rf "$STAGE"
  if [ "$LOCAL_AK3" = "1" ]; then
    echo "[pack:$DEVICE] --local-ak3：用仓库内置模板 anykernel-$DEVICE/"
    cp -a "$ROOT/anykernel-$DEVICE" "$STAGE"
  elif git clone https://github.com/mmxdxmm/AnyKernel3 -b master --single-branch --depth=1 "$STAGE" 2>/dev/null; then
    echo "[pack:$DEVICE] 已克隆 AnyKernel3 master"
  else
    echo "[pack:$DEVICE] clone 失败，回退到仓库内置模板 anykernel-$DEVICE/"
    rm -rf "$STAGE"
    cp -a "$ROOT/anykernel-$DEVICE" "$STAGE"
  fi
  # 用本仓库的定制 anykernel.sh + 运行时开关覆盖/补齐（保证两份交付物一致）
  cp -a "$ROOT/anykernel-$DEVICE/." "$STAGE/"
  rm -rf "$STAGE/.git"
  # 拷贝该设备已编译好的内核产物
  cp "$SRCDIR/Image" "$STAGE/Image"
  cp "$SRCDIR/dtb"   "$STAGE/dtb"
  mkdir -p "$OUT_DIR"
  ( cd "$STAGE" && zip -r9 "$OUT_DIR/$OUTNAME" . -x '*.zip' >/dev/null )
  echo "[pack:$DEVICE] 生成 $OUT_DIR/$OUTNAME"
  verify_pack "$OUT_DIR/$OUTNAME" "$DEVICE"
}

# 打包后自检：交付物必须与 build_out/ 的构建产物逐字节一致。
# 历史上出现过"改了 Image 但 zip 里是旧包""dtb 被 find 顺序污染"两类问题，
# 这里用 cmp + FDT 魔数把交付物钉死在构建产物上，任何一步失败都拒绝出包。
verify_pack() {
  local zip=$1 DEVICE=$2
  local SRCDIR="$ROOT/build_out/${DEVICE}${OUT_SUFFIX}"
  local tmp
  [ -s "$zip" ] || { echo "[pack:$DEVICE] 自检失败：zip 不存在或为空"; exit 1; }
  tmp=$(mktemp -d)
  unzip -q "$zip" Image dtb anykernel.sh -d "$tmp" || {
    echo "[pack:$DEVICE] 自检失败：zip 内缺少 Image/dtb/anykernel.sh"; rm -rf "$tmp"; exit 1; }
  cmp -s "$tmp/Image" "$SRCDIR/Image" || {
    echo "[pack:$DEVICE] 自检失败：zip 内 Image 与 build_out 不一致"; rm -rf "$tmp"; exit 1; }
  cmp -s "$tmp/dtb" "$SRCDIR/dtb" || {
    echo "[pack:$DEVICE] 自检失败：zip 内 dtb 与 build_out 不一致"; rm -rf "$tmp"; exit 1; }
  # 魔数 0xd00dfeed：确认 dtb 段是 FDT 拼接体而不是被截断/误写成别的文件
  [ "$(head -c 4 "$tmp/dtb" | od -An -tx1 | tr -d ' \n')" = "d00dfeed" ] || {
    echo "[pack:$DEVICE] 自检失败：dtb 不是合法 FDT（魔数不符）"; rm -rf "$tmp"; exit 1; }
  grep -q "device.name1=${DEVICE}" "$tmp/anykernel.sh" || {
    echo "[pack:$DEVICE] 自检失败：anykernel.sh 的 device.name1 不是 ${DEVICE}"; rm -rf "$tmp"; exit 1; }
  rm -rf "$tmp"
  echo "[pack:$DEVICE] 自检通过：Image/dtb 与 build_out 逐字节一致，dtb 为合法 FDT，设备名匹配"
}

# ---------- 主流程 ----------
if [ "$PACK_ONLY" != "1" ]; then
  verify_source_markers
fi

for DEVICE in $DEVICES; do
  if [ "$PACK_ONLY" = "1" ]; then
    [ -f "$ROOT/build_out/${DEVICE}${OUT_SUFFIX}/Image" ] && \
      [ -f "$ROOT/build_out/${DEVICE}${OUT_SUFFIX}/dtb" ] || {
      echo "缺少 $DEVICE 产物（build_out/${DEVICE}${OUT_SUFFIX}/Image 或 dtb）"; exit 1; }
    pack_device "$DEVICE"
    continue
  fi

  [ -f "arch/arm64/configs/${DEVICE}_defconfig" ] || {
    echo "缺少 arch/arm64/configs/${DEVICE}_defconfig"; exit 1; }
  # 每个设备独享一次 KSU 集成/清理周期，cas 与 cmi 之间、不同形态之间
  # 都不会有源码覆盖/配置残留污染。
  if [ "$KSU" = "1" ]; then
    trap cleanup_ksu EXIT
    setup_ksu
  fi
  echo "===== 编译 $DEVICE (KSU=$KSU, variant=${KSU_VARIANT:-standard}) ====="
  rm -rf out/
  BUILD_LOG="$ROOT/build_${DEVICE}${OUT_SUFFIX}.log"
  : > "$BUILD_LOG"
  make CFLAGS="$CFLAGS" CXXFLAGS="$CFLAGS" LDFLAGS="$LDFLAGS" $MAKE_ARGS ${DEVICE}_defconfig
  apply_ksu_switch
  apply_config_extras
  apply_memopt_config
  # 让 Kconfig 收敛后再校验，防止 oldconfig 把 choice 选回 ZMAKO
  make $MAKE_ARGS olddefconfig
  verify_memopt_config
  verify_ksu_variant_config
  make CFLAGS="$CFLAGS" CXXFLAGS="$CFLAGS" LDFLAGS="$LDFLAGS" $MAKE_ARGS -j$(nproc) 2>&1 | tee -a "$BUILD_LOG"
  # 编译后再次校验：确认 make 没有把内存优化配置改回去
  verify_memopt_config
  verify_ksu_variant_config
  if [ "$KSU" = "1" ]; then
    if [ "$KSU_NOGKI" = "1" ]; then
      grep -q -- "-- KPM is disabled" "$BUILD_LOG" || {
        echo "[verify] nogki 构建日志缺少 KPM disabled 标记"; exit 1; }
    else
      grep -q -- "-- KPM is enabled" "$BUILD_LOG" || {
        echo "[verify] susfs+kpm 构建日志缺少 KPM enabled 标记"; exit 1; }
    fi
  fi
  summarize_build_log "$BUILD_LOG"
  [ -f out/arch/arm64/boot/Image ] || { echo "编译失败：未生成 Image"; exit 1; }
  if [ "$KSU" = "1" ] && [ "$KSU_NOGKI" != "1" ]; then
    # 仅 susfs+kpm 形态注入 KernelPatch(kpimg/SukiSU KPM)；无 kpm 形态保持原始 Image
    patch_kernel_image
  fi
  # boot.img 的 dtb 段必须与产线一致：AndroidKernel.mk:209-211 用
  #   cat $(KERNEL_OUT)/arch/arm64/boot/dts/vendor/qcom/*.dtb > dtb.img
  # 即「vendor/qcom 下的 *.dtb，按 glob 字典序拼接」。
  # 旧实现 find 全树 + 文件系统顺序：集合相同但顺序不可复现（每次编译可能不同），
  # 且与厂商顺序不一致；bootloader 按 board-id/msm-id 选 FDT，顺序漂移是黑屏/不开机隐患。
  ( export LC_ALL=C; cat out/arch/arm64/boot/dts/vendor/qcom/*.dtb ) > out/arch/arm64/boot/dtb
  [ -s out/arch/arm64/boot/dtb ] || { echo "编译失败：dtb 为空（vendor/qcom 下无 *.dtb）"; exit 1; }

  # 立即另存（下个设备会 rm -rf out/，避免覆盖第一个设备产物）
  mkdir -p "build_out/${DEVICE}${OUT_SUFFIX}"
  cp out/arch/arm64/boot/Image "build_out/${DEVICE}${OUT_SUFFIX}/Image"
  cp out/arch/arm64/boot/dtb   "build_out/${DEVICE}${OUT_SUFFIX}/dtb"
  cp out/.config               "build_out/${DEVICE}${OUT_SUFFIX}/.config"
  cp out/System.map            "build_out/${DEVICE}${OUT_SUFFIX}/System.map"

  pack_device "$DEVICE"

  # 该设备构建完成后立刻还原 KSU 覆盖源码，再进入下一个设备/下一次构建
  if [ "$KSU" = "1" ]; then
    cleanup_ksu
    trap - EXIT
  fi
done

echo "完成。刷机 zip 位于 $OUT_DIR/N0kernel_*_anykernel3.zip"
