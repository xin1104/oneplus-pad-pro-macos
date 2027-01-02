#!/usr/bin/env bash
# 一键编译 OPD2404 开源 UFS (PadUfsEspDxe) UEFI 启动镜像（WSL2 / Linux）
# 只生成用于 fastboot boot 纯内存测试的 boot-open-ufs.img，不修改任何分区或熔断位。
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

TARGET="${TARGET:-DEBUG}"
OUT_IMG="${OUT_IMG:-$ROOT/out/open-ufs/boot-open-ufs.img}"

echo "=== [1/3] 检查源码目录 ==="
if [ ! -d "$ROOT/sources/uefi-caihong" ] || [ ! -d "$ROOT/sources/UniXNU" ]; then
  echo "缺少 sources/uefi-caihong 或 sources/UniXNU。"
  echo "请先按仓库文档拉齐源码子模块 / 执行一次基础环境初始化，再运行本脚本。"
  exit 1
fi

echo "=== [2/3] 同步 caihongPkg (含 PadUfsEspDxe) 到 sources/uefi-caihong ==="
UNIXNU_UEFI="$ROOT/sources/uefi-caihong" python3 "$ROOT/scripts/prepare_pad_firmware.py"

echo "=== [3/3] 编译 PAD_OPEN_UFS=1 UEFI 并打包 boot-open-ufs.img ==="
mkdir -p "$(dirname "$OUT_IMG")"
UNIXNU_UEFI="$ROOT/sources/uefi-caihong" python3 "$ROOT/scripts/build_pad_firmware_probe.py" \
  --ufs-boot \
  --open-ufs \
  --desktop-release \
  --target "$TARGET" \
  --output "$OUT_IMG"

echo ""
echo "编译完成：$OUT_IMG"
echo "请在 Windows 命令行执行纯内存安全测试（不要 flash 到 boot_a）："
echo "  fastboot boot boot-open-ufs.img"
