#!/usr/bin/env bash
# prepare.sh — 第一次 clone 仓库后跑一下
# 1. 确保 submodule 已拉取（esp-mosaico-bsp + esp-mosaico-utils）
# 2. copy 改过的 MultiNet 命令词表到 managed_components（managed_components 被 gitignore 了）
# 3. 检查 ESP-IDF 环境

set -e

PROJECT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
COMMANDS_TARGET="$PROJECT_DIR/managed_components/espressif__esp-sr/model/multinet_model/fst/commands_cn.txt"
COMMANDS_PATCH="$PROJECT_DIR/patches/commands_cn.txt"

echo "=== v3-wasp-2 prepare ==="

# 1. 确保 submodule 已拉取
if [ -d "$PROJECT_DIR/submodule/esp-mosaico-bsp" ] && [ -d "$PROJECT_DIR/submodule/esp-mosaico-utils" ]; then
    echo "[OK] submodule esp-mosaico-bsp + esp-mosaico-utils 已存在"
else
    echo "[拉取] 正在初始化 submodule..."
    cd "$PROJECT_DIR"
    git submodule update --init --recursive
fi

# 2. 确保 esp-sr 组件已被 idf.py 下载（没有的话构建时会自动下载，这里只做提示）
if [ ! -d "$PROJECT_DIR/managed_components/espressif__esp-sr" ]; then
    echo "[提示] managed_components/espressif__esp-sr 还不存在。"
    echo "       第一次跑 idf.py build 会自动下载。之后再跑一次 prepare.sh copy 命令词。"
else
    # copy 命令词表（覆盖 esp-sr 原始版本）
    mkdir -p "$(dirname "$COMMANDS_TARGET")"
    cp "$COMMANDS_PATCH" "$COMMANDS_TARGET"
    echo "[OK] 命令词表已 copy 到 managed_components"
fi

# 3. 检查 ESP-IDF
if command -v idf.py &>/dev/null; then
    echo "[OK] idf.py 可用"
else
    echo "[警告] idf.py 不在 PATH。请先 source ESP-IDF 的 export.sh"
fi

echo "=== prepare 完成 ==="
echo "接下来：bash scripts/build.sh"
