#!/usr/bin/env bash
# ============================================================================
#  ESP32-WROOM-32U DevKit 定制固件 · 全量编译（清空构建缓存，从零编译）
#  用法:  ./全量编译.sh                    全量编译 + 验证 + 输出 + 分发
#         ./全量编译.sh flash /dev/ttyUSB0  全量编译完成后直接烧录
#  说明:  内部调用本板型目录的 build.sh clean；平时增量编译用 ./build.sh
# ============================================================================
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BOARD_BUILD="$SCRIPT_DIR/build.sh"
if [[ ! -f "$BOARD_BUILD" ]]; then
    echo "[ERROR] 找不到板级编译脚本: $BOARD_BUILD" >&2
    exit 1
fi
exec bash "$BOARD_BUILD" clean "$@"
