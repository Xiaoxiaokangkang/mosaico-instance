#!/usr/bin/env bash
# build.sh — 一键构建 v3-wasp-2
# 自动删 srmodels 缓存确保命令词表生效；构建产物同时复制到 releases/

set -e

PROJECT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="$PROJECT_DIR/build"
RELEASES_DIR="$PROJECT_DIR/releases"
MOSAICO_PY="$PROJECT_DIR/submodule/esp-mosaico-utils/mosaico-tools/mosaico.py"

echo "=== v3-wasp-2 build ==="

# 1. 拉 submodule + copy 命令词
bash "$PROJECT_DIR/scripts/prepare.sh"

# 2. 强制重建 srmodels.bin（命令词表改动后必须）
if [ -d "$BUILD_DIR/srmodels" ]; then
    echo "[clean] 清除 srmodels 缓存，强制重打命令模型..."
    rm -rf "$BUILD_DIR/srmodels"
fi

# 3. 构建
cd "$PROJECT_DIR"
export PATH="$HOME/.espressif/tools/cmake/3.30.2/CMake.app/Contents/bin:$PATH"
. ~/esp/esp-idf-mosaico/export.sh >/dev/null 2>&1 || true

idf.py -B build build

echo "[OK] 构建完成"

# 4. 复制产物到 releases/
mkdir -p "$RELEASES_DIR"
cp "$BUILD_DIR/voice_pet2.bin" "$RELEASES_DIR/"
cp "$BUILD_DIR/srmodels/srmodels.bin" "$RELEASES_DIR/" 2>/dev/null || true
cp "$BUILD_DIR/bootloader/bootloader.bin" "$RELEASES_DIR/" 2>/dev/null || true
cp "$BUILD_DIR/partition_table/partition-table.bin" "$RELEASES_DIR/" 2>/dev/null || true

echo "[OK] 固件已复制到 releases/"
ls -lh "$RELEASES_DIR/"

echo ""
echo "=== 刷机 ==="
echo "cd \"$PROJECT_DIR\""
echo "python3 \"$MOSAICO_PY\" iris system-update --project ."
