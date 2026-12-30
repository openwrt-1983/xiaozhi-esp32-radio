#!/usr/bin/env bash
set -euo pipefail

# ============================================================================
#  esp32_wroom_32u（ESP32-WROOM-32U 4MB, no PSRAM）一键编译脚本
#  用法:  ./build.sh           编译 + 验证 + 输出 + 分发
#         ./build.sh flash     编译 + 验证 + 输出 + 分发 + 烧录 (需接串口)
#         ./build.sh clean     清理 build 目录后编译
# ============================================================================

# ---- 路径配置（全部按脚本位置推导，移动硬盘挂载点变了也能用）----
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# 官方源码只读；构建缓存统一写入 $OFFICIAL_DIR/.build/esp32_wroom_32u，
# 固件产物写入本板 $SCRIPT_DIR/out，构建不改动其他版型。
# 可用 XIAOZHI_OFFICIAL_DIR 指定全新官方源码目录；默认向上查找 main/CMakeLists.txt。
OFFICIAL_DIR="${XIAOZHI_OFFICIAL_DIR:-}"
if [[ -z "$OFFICIAL_DIR" ]]; then
    # 从板级目录的父目录开始向上找：本板自己是源码根布局，也有 main/CMakeLists.txt，
    # 若从 $SCRIPT_DIR 起找会误把板级目录当官方根（S3 同款修复）。
    OFFICIAL_DIR="$(dirname "$SCRIPT_DIR")"
    while [[ ! -f "$OFFICIAL_DIR/main/CMakeLists.txt" ]]; do
        OFFICIAL_DIR="$(dirname "$OFFICIAL_DIR")"
        if [[ "$OFFICIAL_DIR" == "/" ]]; then
            echo "[ERROR] 未找到官方源码根目录，可设置 XIAOZHI_OFFICIAL_DIR" >&2
            exit 1
        fi
    done
fi
if [[ ! -f "$OFFICIAL_DIR/main/CMakeLists.txt" ]]; then
    echo "[ERROR] 官方源码目录无效: $OFFICIAL_DIR" >&2
    exit 1
fi
BOARD_WORK_DIR="$OFFICIAL_DIR/.build/esp32_wroom_32u"
BUILD_PROJECT="$BOARD_WORK_DIR/project"
mkdir -p "$BOARD_WORK_DIR"
# 每次从官方模板复制独立工程；--delete 只清理本板 .build/esp32_wroom_32u/project。
# 排除其他板级目录、统一构建缓存根目录和所有旧构建产物，各板不再共享任何构建状态。
rsync -a --delete \
    --exclude='/.git/' --exclude='/.build/' --exclude='/myesp32/' --exclude='/build/' --exclude='/out/' \
    --exclude='/managed_components/' --exclude='/components/' \
    --exclude='sdkconfig' --exclude='sdkconfig.old' --exclude='dependencies.lock' \
    --exclude='main/boards/aitver/myesp32/' \
    --exclude='main/assets/lang_config.h' --exclude='main/mmap_generate_emoji.h' \
    "$OFFICIAL_DIR/" "$BUILD_PROJECT/"
PROJECT_DIR="$BUILD_PROJECT"
# /mnt/sdb1/esp32 这一层（项目在 esp32/ym/xiaozhi-esp32-radio）
# 向上搜索便携编译环境（env/ 目录），移动硬盘挂载点变了也能找到
ROOT_DIR="$OFFICIAL_DIR"
while [[ ! -d "$ROOT_DIR/env/esp-idf" ]]; do
    ROOT_DIR="$(dirname "$ROOT_DIR")"
    if [[ "$ROOT_DIR" == "/" ]]; then
        echo "[ERROR] 未找到便携编译环境 env/（从 $PROJECT_DIR 向上搜索）" >&2
        exit 1
    fi
done

# 便携编译环境（移动硬盘版）：<ROOT_DIR>/env/{esp-idf,.espressif,python}
# 本地旧环境已删除，这里为唯一编译环境；找不到直接报错，不再静默回退
ENV_DIR="$ROOT_DIR/env"
if [[ ! -d "$ENV_DIR/esp-idf" || ! -d "$ENV_DIR/.espressif" || ! -x "$ENV_DIR/python/bin/python3.12" ]]; then
    echo "[ERROR] 便携编译环境不完整: $ENV_DIR" >&2
    echo "        需要包含 esp-idf/ .espressif/ python/ 三个目录（随移动硬盘一起迁移）" >&2
    exit 1
fi
IDF_PATH="$ENV_DIR/esp-idf"
export IDF_TOOLS_PATH="$ENV_DIR/.espressif"
PY312_DIR="$ENV_DIR/python/bin"
export IDF_PATH
BOARD_SYMBOL="CONFIG_BOARD_TYPE_ESP32_WROOM_32U"
BOARD_NAME="esp32_wroom_32u"

# 构建产物只写本板 out/；全量包另按板型代号分发，避免各板同名覆盖。
OUT_DIR="$SCRIPT_DIR/out"
DIST_DIRS=(
    "/mnt/sdb1/esp32/666"
    "/mnt/sdc1/xz/xiaozhi-esp32-radio"
)

# 产物文件名（板型代号 + 烧录地址；LFS 由设备挂载时初始化，不单独输出）
FW_NAME="xiaozhi-esp32-wroom32u-app-0x10000.bin"                 # app，烧录 0x10000
ASSETS_NAME="xiaozhi-esp32-wroom32u-generated-assets-0x38c000.bin" # 资源，烧录 0x38c000
BOOTLOADER_NAME="xiaozhi-esp32-wroom32u-bootloader-0x0.bin"        # bootloader，烧录 0x0
PARTITION_NAME="xiaozhi-esp32-wroom32u-partition-table-0x8000.bin" # 分区表，烧录 0x8000
MERGED_NAME="xiaozhi-esp32-wroom32u-full-0x0.bin"                 # 全量合并包，烧录 0x0

# ---- 颜色输出 ----
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
NC='\033[0m'

info()  { echo -e "${GREEN}[INFO]${NC} $*"; }
warn()  { echo -e "${YELLOW}[WARN]${NC} $*"; }
error() { echo -e "${RED}[ERROR]${NC} $*"; }

# 带时间戳运行：每行输出标相对秒数，同时落盘 $BOARD_WORK_DIR/build.log。
# 用途：识别“Skipping optional dependency 后卡住”到底卡在哪一步哪一秒。
# 用法：run_ts idf.py reconfigure / run_ts idf.py build
# 注：ninja 的进度条(\r 刷新)会攒到换行才显示，属正常，不影响编译。
BUILD_TS_LOG="$BOARD_WORK_DIR/build.log"
run_ts() {
    local t0 rc=0
    t0=$(date +%s)
    echo "--- run_ts $* (started $(date '+%T')) ---" >> "$BUILD_TS_LOG"
    "$@" 2>&1 | while IFS= read -r l; do
        printf '[%4ds] %s\n' "$(($(date +%s) - t0))" "$l"
    done | tee -a "$BUILD_TS_LOG" || rc=$?
    return $rc
}

# ---- 切换到项目根目录 ----
cd "$PROJECT_DIR"

# ---- sdkconfig 策略（不还原）----
# 脚本会把板型/语言/WiFi 缓冲/分区/socket 等修正写进 sdkconfig，这些就是下一次构建和
# 手动 idf.py 构建应该保持的真实配置，因此构建成功后不还原。
# 历史教训：曾用 EXIT trap 恢复“构建前旧快照”，结果把修正全部回滚（且进程被 kill 时
# 还留下 .sdkconfig.build_snapshot），该机制已废弃，本脚本不依赖任何 trap。

# ---- 激活 ESP-IDF 环境 ----
info "激活 ESP-IDF ...（$IDF_PATH）"
# 系统 python3 是 3.14（IDF venv 要 3.12），强制用指定的 3.12
if [[ -x "$PY312_DIR/python3" ]]; then
    export PATH="$PY312_DIR:$PATH"
fi
# 便携 CMake 优先于系统 /usr/bin/cmake（系统 3.16 低于 ESP-IDF 6.1 要求）。
BUNDLED_CMAKE_BIN="$ROOT_DIR/build-tools/build-env/cmake/bin"
if [[ -x "$BUNDLED_CMAKE_BIN/cmake" ]]; then
    export PATH="$BUNDLED_CMAKE_BIN:$PATH"
fi
source "$IDF_PATH/export.sh" 2>"$BOARD_WORK_DIR/idf_export_err.log" || true
if ! command -v idf.py &>/dev/null; then
    error "ESP-IDF 激活失败！idf.py 不在 PATH 中"
    cat "$BOARD_WORK_DIR/idf_export_err.log" 2>/dev/null | tail -5
    error "请检查: $IDF_PATH/export.sh 是否存在"
    exit 1
fi
info "ESP-IDF 激活成功"

# ---- 清理模式 ----
if [[ "${1:-}" == "clean" ]]; then
    info "清理 build 目录（全量重编）..."
    # 不用 idf.py fullclean：它会校验 managed_components 哈希，而本脚本按设计
    # 会覆盖组件里的 wifi_config 修改文件，fullclean 必然报哈希错退出。
    # 全量编译只需清掉构建缓存，managed_components 保留（脚本会重新同步覆盖）。
    rm -rf "$PROJECT_DIR/build"
    shift
fi

# ---- 同步板级 sdkconfig → 工程根（板级目录是唯一源）----
# 板级 sdkconfig 已含：esp32 / ESP32_WROOM_32U / flash 4MB / WAKE_WORD_DISABLED / 中文 / UART0 控制台。
# 教训（12-27）：工程根 sdkconfig 曾被重配成 FLASHSIZE_16MB，镜像头声明 16MB，
# 4MB 芯片启动即 assert 死循环；两块板共用工程根，从此以板级副本为准，编译前同步。
SKC_SRC="$SCRIPT_DIR/sdkconfig"
if [[ -f "$SKC_SRC" ]]; then
    if [[ ! -f "$PROJECT_DIR/sdkconfig" ]] || ! cmp -s "$SKC_SRC" "$PROJECT_DIR/sdkconfig"; then
        cp "$SKC_SRC" "$PROJECT_DIR/sdkconfig"
        info "同步: 板级 sdkconfig → 工程根（板级配置为准）"
    fi
fi

# ---- 同步板级 dependencies.lock.esp32 → 工程根 dependencies.lock（板级目录是唯一源）----
# 板级 dependencies.lock.esp32 是本板权威锁文件，只同步到本板独立工程。
LOCK_SRC="$SCRIPT_DIR/dependencies.lock.esp32"
if [[ ! -f "$LOCK_SRC" ]]; then
    error "缺少板级 WROOM-32U 依赖锁文件: $LOCK_SRC"
    exit 1
fi
if ! grep -q '^target: esp32$' "$LOCK_SRC"; then
    error "板级锁文件 target 不是 esp32: $LOCK_SRC"
    exit 1
fi
if [[ ! -f "$PROJECT_DIR/dependencies.lock" ]] || ! cmp -s "$LOCK_SRC" "$PROJECT_DIR/dependencies.lock"; then
    cp "$LOCK_SRC" "$PROJECT_DIR/dependencies.lock"
    info "同步: 板级 dependencies.lock.esp32 → 工程根（target: esp32，离线锁）"
fi

# ---- 组件备份同步（默认 myesp32/组件备份/<板型>/，以 dependencies.lock.esp32 为唯一权威）----
# 与 C3/S3 同约定：组件备份统一放在 myesp32/组件备份/esp32_wroom_32u/，按版型隔离。
# 该目录是联网下载组件的默认落点（下载成功后自动回填保存）；离线构建从这里恢复。
# 规则（自动自愈，无需人工干预）：
#   1. 从板级锁导出权威组件清单 "<目录名> <component_hash>"；
#   2. 备份里有且 hash 与锁一致 -> 复制到工程 managed_components/（缺或不符时才复制）；
#   3. 备份里缺、或 hash 与锁不符 -> 记入 NEED_DOWNLOAD，交给下方"下载段"联网补齐/校正并回填；
#   4. 清理工程与备份里不在白名单的残留（如 C3 专属 78__uart-uhci，esp32 编译会报 UHCI/GDMA 错）。
BOARD_COMPS="$SCRIPT_DIR/../组件备份/$BOARD_NAME"
mkdir -p "$BOARD_COMPS"
mkdir -p "$PROJECT_DIR/managed_components"

COMP_MANIFEST="$BOARD_WORK_DIR/components.manifest"
python3 - "$LOCK_SRC" "$COMP_MANIFEST" <<'PY'
import sys, yaml
d = yaml.safe_load(open(sys.argv[1]))
with open(sys.argv[2], 'w') as f:
    for k, v in sorted(d['dependencies'].items()):
        if k == 'idf':
            continue
        f.write(f"{k.replace('/', '__')} {v.get('component_hash', '')}\n")
PY

RESTORED=0
NEED_DOWNLOAD=0
while read -r comp_name want_hash; do
    [[ -n "$comp_name" ]] || continue
    comp_src="$BOARD_COMPS/$comp_name"
    comp_dst="$PROJECT_DIR/managed_components/$comp_name"
    have_hash="$(cat "$comp_src/.component_hash" 2>/dev/null || true)"
    # 备份缺失或 hash 与锁不符：不复制到工程，标记待联网下载校正
    if [[ ! -d "$comp_src" || "$have_hash" != "$want_hash" ]]; then
        warn "备份缺失或与锁不符，待下载校正: $comp_name"
        NEED_DOWNLOAD=$((NEED_DOWNLOAD + 1))
        continue
    fi
    # 备份正确：与工程对比后复制过去
    if [[ ! -d "$comp_dst" ]] || ! cmp -s "$comp_src/.component_hash" "$comp_dst/.component_hash"; then
        rm -rf "$comp_dst"
        cp -r "$comp_src" "$comp_dst"
        info "恢复 WROOM-32U 组件: $comp_name"
        RESTORED=$((RESTORED + 1))
    fi
done < "$COMP_MANIFEST"

# 清理工程 managed_components 中不在本板白名单的残留组件
PRUNED=0
for comp_dst in "$PROJECT_DIR/managed_components"/*; do
    [[ -d "$comp_dst" ]] || continue
    comp_name="$(basename "$comp_dst")"
    if ! grep -q "^${comp_name} " "$COMP_MANIFEST"; then
        rm -rf "$comp_dst"
        info "清理 esp32 不适用组件: $comp_name"
        PRUNED=$((PRUNED + 1))
    fi
done
# 清理备份中不在白名单的残留组件
for comp_src in "$BOARD_COMPS"/*; do
    [[ -d "$comp_src" ]] || continue
    comp_name="$(basename "$comp_src")"
    if ! grep -q "^${comp_name} " "$COMP_MANIFEST"; then
        rm -rf "$comp_src"
        info "清理备份中多余组件: $comp_name"
    fi
done
info "WROOM-32U 组件核对完成（恢复 $RESTORED 个，待下载校正 $NEED_DOWNLOAD 个，清理 $PRUNED 个）"

# ---- target 校验（板级 sdkconfig 已同步，确保 target 为 esp32）----
# 独立工程使用本板 sdkconfig；这里硬校验 target，防止误用其他架构配置。
TARGET_WANT="esp32"
if ! grep -q "^CONFIG_IDF_TARGET=\"${TARGET_WANT}\"" sdkconfig; then
    error "sdkconfig target 不是 ${TARGET_WANT}（板级 sdkconfig 同步失败？）"
    exit 1
fi
if grep -q "^CONFIG_SPIRAM=y" sdkconfig; then
    error "ESP32-WROOM-32U 无 PSRAM，sdkconfig 中仍有 CONFIG_SPIRAM=y"
    exit 1
fi
info "target 校验通过: ${TARGET_WANT}（无 PSRAM）"

# ---- 分区表同步（每次构建都做，不限 target 切换分支）----
# WROOM-32U 分区表：保留 otadata，factory 3.4844MB + assets 392K + lfs 72K
# 权威副本在 myesp32/esp32_wroom_32u/partitions/v2/4m-esp32-wroom-32u.csv，编译前无条件 cp 到
# partitions/v2/ 并确保 sdkconfig 指向它（否则板级副本更新后不生效）。
PARTITION_CSV="$SCRIPT_DIR/partitions/v2/4m-esp32-wroom-32u.csv"
if [[ -f "$PARTITION_CSV" ]]; then
    mkdir -p "$PROJECT_DIR/partitions/v2"
    cp "$PARTITION_CSV" "$PROJECT_DIR/partitions/v2/4m-esp32-wroom-32u.csv"
    if ! grep -q '^CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions/v2/4m-esp32-wroom-32u.csv"' sdkconfig 2>/dev/null; then
        sed -i '/^CONFIG_PARTITION_TABLE_CUSTOM_FILENAME=/d' sdkconfig 2>/dev/null || true
        echo 'CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions/v2/4m-esp32-wroom-32u.csv"' >> sdkconfig
    fi
    info "分区表已同步: 4m-esp32-wroom-32u.csv（factory 3.4844MB + assets 392K + lfs 72K）"
fi

# ---- 手动导出 xtensa-esp-elf 工具链（idf_tools.py 未注册此工具链时的兜底）----
XTENSA_BIN=$(ls -d "$IDF_TOOLS_PATH/tools/xtensa-esp-elf"/*/xtensa-esp-elf/bin 2>/dev/null | head -1)
if [[ -n "$XTENSA_BIN" && -x "$XTENSA_BIN/xtensa-esp32-elf-gcc" ]]; then
    export PATH="$XTENSA_BIN:$PATH"
    info "已手动导出 xtensa 工具链: $XTENSA_BIN"
fi

# ---- sdkconfig 存在性 + 关键能力守卫（唤醒词 / 中文 / USB 控制台）----
if [[ ! -f "$PROJECT_DIR/sdkconfig" ]]; then
    error "找不到 sdkconfig: $PROJECT_DIR/sdkconfig"
    exit 1
fi
# ---- 关键能力守卫（语言 / USB 控制台）----
# 教训（2026-12-24）：重新生成 sdkconfig 会让 Kconfig 默认值覆盖这些项——
# 语言变英文、控制台变 UART0（与 USB 冲突），编出来的固件串口看不到东西。
#
# 唤醒词在 reconfigure 之后注入（见下方板型注入段），因为 reconfigure 会重生成
# sdkconfig 冲掉唤醒词配置。这里只预置语言和控制台。
for kv in "CONFIG_WAKE_WORD_DISABLED=y" "CONFIG_LANGUAGE_ZH_CN=y" "CONFIG_ESP_CONSOLE_UART_DEFAULT=y"; do
    grep -q "^${kv}$" sdkconfig || echo "${kv}" >> sdkconfig
done
info "关键配置预置通过：唤醒词=禁用(无 PSRAM ESP32 不支持 ESP-SR) / 语言=简体中文 / 控制台=UART0"

# ---- WiFi 收发缓冲：电台播放时唤醒与音频任务全释放(free_heap≈101KB)，窗口按 4732 R685 给足 ----
# 【xg63/xg64】DYNAMIC_RX 8→24、STATIC_RX 2→4、RX_BA_WIN 6→8、TCP_WND 11520→32768：
# 官方《Wi-Fi Performance and Power Save》要求 TCP_WND≈接收缓冲且不超之；
# 24×1600=38400B > 32768 窗口，与 4732 R685 治本窗口值对齐（该机同网络同 CNR 源站验证「大流量不断流、流畅播放」）。
# 关键：DYNAMIC_RX 是动态按需池（非开机常驻），播电台时 WakeNet/Opus 全释放有 ~99KB 空闲堆，
# 唤醒对话时无大流量池自动收缩，故无需再为唤醒保守压窗口；
# 【xg64】IDF wifi_init.c 硬约束 RX_BA_WIN<=2*STATIC_RX 且 <=DYNAMIC_RX，故 STATIC_RX 2→4(+3.2KB 常驻)、
# RX_BA_WIN 6→8（满足 8<=2*4=8 且 8<=24，比原 6 更大）；DYNAMIC_TX=16 不变。
# 【xg66】配网完成浏览器打不开根因：xg63 把 TCP_WND 从 5760 提到 32768(≈22 个 MSS)，
# 却漏配 LWIP_TCP_RECVMBOX_SIZE(仍=6，官方要求 WND/MSS+2≈24) 且 DYNAMIC_RX=24 放大
# WiFi 缓冲，而 TCP_WND 是每 socket 窗口——配网完成瞬间 httpd 4 槽 + MQTT TLS 握手 +
# DNS/SNTP 多 socket 并发、堆最紧，多 socket×32KB 窗口 + 6 槽接收邮箱把 pbuf 打爆、
# 丢包重传 → 浏览器 GET 首页反复超时（「很久才打开/打不开」）。xg65 只降 SND_BUF(发送方向)
# 治不了接收侧故无效。4732 R685 当年是把 WND 65534→32768 同时 RECVMBOX 6→48 配套才治本。
# 按官方三条硬规则配成 C3 堆能承受、且电台吞吐充足的平衡档（对齐 4732「窗口≤接收缓冲、
# RECVMBOX≈WND/MSS+2」同源方法，按 C3 无 PSRAM 保守取值）：
#   1) RX_BA_WIN(6) <= 2*STATIC_RX(3*2=6) 且 <= DYNAMIC_RX(8)   [IDF wifi_init.c 硬约束]
#   2) TCP_WND(11520) <= 接收缓冲(DYNAMIC_RX 8*1600=12800)        [官方 Wi-Fi Performance]
#   3) RECVMBOX(10) >= WND/MSS+2(11520/1440+2=10)                [lwIP Kconfig 推荐]
# TCP_SND_BUF=5760 保持(xg65)；电台吞吐 11520/40ms≈281KB/s >> CNR 25KB/s，流畅不降。
# 【xg100】320kbps(40KB/s)贴边码率 in 11520 窗口下偶发丢包重传塌缩到 4~6KB/s：
# 实测同 320 源站 PC curl 稳定 41~46KB/s、RSSI -48dBm、CPU 16~28%、heap 56~63K，
# 排除源站/无线/内存/解码，瓶颈在设备 TCP 接收侧。按官方三条硬规则温和上调配套档
#（绝不照搬 xg63 的 32768 激进值，避免重蹈配网打不开）：
#   1) RX_BA_WIN(6) <= 2*STATIC_RX(3*2=6) 且 <= DYNAMIC_RX(14)    [IDF wifi_init.c 硬约束, STATIC_RX 不变→常驻堆零增长]
#   2) TCP_WND(20480) <= 接收缓冲(DYNAMIC_RX 14*1600=22400)       [官方 Wi-Fi Performance]
#   3) RECVMBOX(17) >= WND/MSS+2(20480/1440+2=16.2)              [lwIP Kconfig 推荐, xg63 漏配曾打爆 pbuf]
# 另 RTO_TIME 1500→500ms 加快偶发丢包重传恢复（初始 RTO，长连接自适应收敛，仅影响建连初期/RTT 估计失效）。
# 相对 xg63 打爆档（WND 32768 / DYNAMIC_RX 24 / RECVMBOX 6）WND 小 37.5%、DYNAMIC_RX 小 42%、
# RECVMBOX 6→17 配套，pbuf 压力显著更低；DYNAMIC_RX 动态按需池无大流量自动收缩，唤醒对话 listening 堆不受常驻挤压。
# STATIC_RX=3 / RX_BA_WIN=6 / DYNAMIC_TX=16 / TCP_SND_BUF=5760 全部保持不变。
# 【xg111】按 4732 R685 真实口径补齐 WiFi 接收池余量（用户指出「WIFI码率不够 4732 也有」→复查 4732 台账）：
# 4732 R685 根治「高速突发→丢包重传→十几秒断流后突发」（用户实测「大流量也不断流了、流畅播放」）的口径是
#   STATIC_RX=8 / DYNAMIC_RX=32 / RX_BA_WIN=16（接收池 32×1600≈51KB），TCP_WND 32768（≈23 MSS），
#   RECVMBOX=48 —— 窗口只占动态接收池 64%、留 ~9 个缓冲给突发/管理帧，不是「窗口≤池」就算数。
# 本板 xg100 的 14 缓冲(22400B) 配 20480 窗口占用 91%、只剩 1.2 个缓冲余量：源站 200ms 粒度突发时
# 动态 RX 池被窗口本身吃满、后续帧直接丢 → TCP 重传塌缩到 6KB/s、PCM 持续 underrun（日志 down=6KB/s up=1KB/s、
# PC 同源 curl 稳 31.6KB/s、ping 设备 0 丢包 RTT 5ms、RSSI -41，排除源站/PHY/信号）。
# 按 4732 同口径对齐比例（仍是 C3 无 PSRAM 的省内存档）：
#   DYNAMIC_RX 14→20（池 20×1600=32000B，TCP_WND 20480 = 64%，与 4732 的 32768/51200 完全同比例，留 ~7 缓冲余量）
#   STATIC_RX 3→4、RX_BA_WIN 6→8（满足 IDF 硬约束 8<=2*4 且 8<=20；4732 为 16，本板按常驻省 1 缓冲取 8）
#   RECVMBOX 17→20（WND/MSS+2=16.2，留余量；4732 用 2× 余量，本板不放大窗口故 20 足够）
# 内存账：STATIC +1×1.6KB 常驻；DYNAMIC 为按需池，峰值最多 +6×1.6KB=9.6KB（播电台空闲堆 43~50KB 可承受）。
# 不动 DYNAMIC_TX=16 / TCP_SND_BUF=5760 / RTO=500。
# 【xg117】xg116 照搬 4732 R685 完整档（STATIC_RX=8/DYNAMIC_RX=32/WND=32768/RECVMBOX=32）
#   开机即占 ~25KB DRAM，内部堆从 50+KB 掉到 20+KB，违反「不进入网络播放不加载」规矩。
#   回退到折中档：保留 xg116 诊断结论（丢包路径 × 小窗口），但幅度对 C3 无 PSRAM 取中间值。
#   ①诊断链不变：到日本源路径丢包（大包 20%/小包 50%）× TCP_WND 20480(≈14 MSS) → 重传吞吐塌。
#   ②折中：TCP_WND 20480→24576(≈17 MSS，+20%)，DYNAMIC_RX 20→24（池 38400B，窗口占 64%
#     与 4732 同比例），RECVMBOX 20→24（WND/MSS+2≈19 留余量），STATIC_RX=4/RX_BA_WIN=8 不变。
#   内存账（峰值）：STATIC_RX 不变零常驻增长；DYNAMIC_RX 峰值 +6.4KB；RECVMBOX +几槽；
#     合计峰值多吃 ~10KB，开机空闲堆 ~40KB（比 xg116 的 25KB 省 15KB）。
#   IDF 硬约束核对：RX_BA_WIN 8<=2*STATIC_RX(4)=8 且 8<=DYNAMIC_RX(24)；窗口 24576=池 64%。
for kv in "CONFIG_ESP_WIFI_STATIC_RX_BUFFER_NUM=4" \
          "CONFIG_ESP_WIFI_DYNAMIC_RX_BUFFER_NUM=24" \
          "CONFIG_ESP_WIFI_DYNAMIC_TX_BUFFER_NUM=16" \
          "CONFIG_ESP_WIFI_RX_BA_WIN=8" \
          "CONFIG_LWIP_TCP_WND_DEFAULT=24576" \
          "CONFIG_LWIP_TCP_SND_BUF_DEFAULT=5760" \
          "CONFIG_LWIP_TCP_RECVMBOX_SIZE=24" \
          "CONFIG_LWIP_TCP_RTO_TIME=500"; do
    key="${kv%%=*}"
    want="${kv#*=}"
    cur=$(grep -m1 "^${key}=" sdkconfig 2>/dev/null | cut -d= -f2 || true)
    if [[ "$cur" != "$want" ]]; then
        if [[ -n "$cur" ]]; then
            sed -i "s/^${key}=.*/${key}=${want}/" sdkconfig
        else
            echo "${key}=${want}" >> sdkconfig
        fi
        warn "WiFi 缓冲校正: ${key} ${cur:-未设置} -> ${want}"
    fi
done
info "WiFi 缓冲检查通过（xg117: STATIC_RX=4 / DYNAMIC_RX=24 / DYNAMIC_TX=16 / RX_BA_WIN=8 / TCP_WND=24576 / TCP_SND_BUF=5760 / RECVMBOX=24 / RTO=500）"

# ---- TLS 入站记录上限守卫（xg78）：必须 16384，不能用 5120 ----
# CONFIG_MBEDTLS_DYNAMIC_BUFFER=y 时 RX 缓冲按记录大小动态按需分配，不常驻占堆；
# 5120 只是编译期常量 MBEDTLS_SSL_IN_BUFFER_LEN(=5453)，被 mbedtls_ssl_fetch_input()
# 用来校验单次记录长度 nb_want。CNR 中国之声 CDN(ngcdn001.cnr.cn) 的 .ts 分片用标准
# 16384 字节 TLS record 下发，nb_want=16389 > 5453-8 → 直接返回 MBEDTLS_ERR_SSL_BAD_INPUT_DATA
# (-0x0087)，导致每个分片首字节读失败、点播全程无声音（xg74 证书/xg76 防 abort 均治不了）。
# 16384 是 TLS1.2 标准最大 record content 与 Kconfig 上限，仅放宽校验上限、不增常驻堆；
# 播电台时堆 ~99KB 空闲 / largest=27648，单片动态 RX 缓冲 ~16717B 可容纳。
# 注：MQTT(api.tenclass.net:8883) 证书链单条记录实测 3974B，仍按实际大小动态分配，不受影响。
if ! grep -q "^CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN=16384$" sdkconfig; then
    warn "CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN 不是 16384，自动修正（5120 会让 16KB TLS 记录报 -0x0087）"
    if grep -q "^CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN=" sdkconfig; then
        sed -i "s/^CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN=.*/CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN=16384/" sdkconfig
    elif grep -q "^# CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN is not set" sdkconfig; then
        sed -i "s/^# CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN is not set.*/CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN=16384/" sdkconfig
    else
        echo "CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN=16384" >> sdkconfig
    fi
fi
info "TLS 入站缓冲检查通过：CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN=16384"

# ---- lwIP socket 上限守卫：Web 配置页 + 小智 WebSocket 共存 ----
# 原来 10 个 socket 太紧（httpd 默认最多占 7 个），连上 WiFi 后小智的 WebSocket/DNS/SNTP
# 再占几个就满了，日志出现 httpd_accept_conn: error in accept (23)(ENFILE)。
# 提到 14 个（多占约 1~2KB 堆），同时 httpd 侧已限制 max_open_sockets=4 + LRU 回收。
if ! grep -q "^CONFIG_LWIP_MAX_SOCKETS=14$" sdkconfig; then
    warn "CONFIG_LWIP_MAX_SOCKETS 不是 14，自动修正（sdkconfig 被重新生成过？）"
    if grep -q "^CONFIG_LWIP_MAX_SOCKETS=" sdkconfig; then
        sed -i "s/^CONFIG_LWIP_MAX_SOCKETS=.*/CONFIG_LWIP_MAX_SOCKETS=14/" sdkconfig
    else
        echo "CONFIG_LWIP_MAX_SOCKETS=14" >> sdkconfig
    fi
fi
info "lwIP socket 上限检查通过：CONFIG_LWIP_MAX_SOCKETS=14"

# ---- 从 config.json 检测 flash 大小 ----
info "检测 flash 大小 ..."
FLASH_SIZE=""
for sz in 4 8 16 32; do
    if grep -q "CONFIG_ESPTOOLPY_FLASHSIZE_${sz}MB=y" "$SCRIPT_DIR/main/boards/aitver/myesp32/esp32_wroom_32u/config.json" 2>/dev/null; then
        FLASH_SIZE="${sz}MB"
        break
    fi
done
if [[ -z "$FLASH_SIZE" ]]; then
    FLASH_SIZE="4MB"  # 默认
    warn "未能从 config.json 检测 flash 大小，默认 ${FLASH_SIZE}"
fi
info "flash 大小: $FLASH_SIZE"

# ---- 创建输出目录（4MB / 8MB / 16MB）----
info "创建输出目录结构 ..."
for sz in 4MB 8MB 16MB; do
    mkdir -p "$OUT_DIR/$sz"
done
OUT_FW_DIR="$OUT_DIR/$FLASH_SIZE"
info "固件输出目录: $OUT_FW_DIR"

# ---- 同步板级 main/ → 工程 main/（板级 main/ 是官方 main/ 的镜像）----
# 板级目录按官方 main/ 布局组织（与 s3-supermini 同构）：顶层 *.cc/*.h、
# CMakeLists.txt、Kconfig.projbuild 及各子目录（audio/ boards/ display/ led/
# protocols/）与官方 main/ 一一对应；板型专属文件（config.h / config.json /
# esp32_wroom_32u_board.cc）在 main/boards/aitver/myesp32/esp32_wroom_32u/，
# 对齐官方 BOARD_DIR 约定。整棵 main/ 树按相对路径原样覆盖同步即可。
info "同步板级 main/ → 工程 main/ ..."
# 清掉工程板级目录下旧结构残留的镜像副本（rsync 排除了该目录，不会自动清理）
rm -rf "$PROJECT_DIR/main/boards/aitver/myesp32/esp32_wroom_32u"
SRC_MAIN="$SCRIPT_DIR/main"
if [[ ! -d "$SRC_MAIN" ]]; then
    error "缺少板级 main/ 源码目录: $SRC_MAIN"
    exit 1
fi
while IFS= read -r -d '' f; do
    rel="${f#$SRC_MAIN/}"
    dst="$PROJECT_DIR/main/$rel"
    mkdir -p "$(dirname "$dst")"
    if [[ ! -f "$dst" ]] || ! cmp -s "$f" "$dst"; then
        cp "$f" "$dst"
        info "  同步: main/$rel"
    fi
done < <(find "$SRC_MAIN" -type f -print0 2>/dev/null)
info "main/ 同步完成"

# ---- 【xg22 / xg31】同步板级本地组件到工程根 components/（ESP-IDF 自动扫描）----
# 本地组件自包含在板级目录 components/ 下，逐文件 cmp 同步到工程根 components/，
# 不依赖联网拉组件、不改官方 main/idf_component.yml，
# 守住「官方源码零手改 + 单拷板级目录即可恢复编译」铁律。
# xg31 新增 libhelix_aac（低内存 AAC-LC 解码器，替代 voaac 51.2KB）。
# xg113 切回 libhelix_mp3（Helix 定点 MP3 解码器，xg104 引入）。
for LOCAL_COMP in esp_littlefs libhelix_aac libhelix_mp3; do
    LFS_COMP_SRC="$SCRIPT_DIR/components/$LOCAL_COMP"
    LFS_COMP_DST="$PROJECT_DIR/components/$LOCAL_COMP"
    if [[ -d "$LFS_COMP_SRC" ]]; then
        mkdir -p "$LFS_COMP_DST"
        LFS_CHANGED=0
        while IFS= read -r -d '' f; do
            rel="${f#$LFS_COMP_SRC/}"
            dst="$LFS_COMP_DST/$rel"
            mkdir -p "$(dirname "$dst")"
            if [[ ! -f "$dst" ]] || ! cmp -s "$f" "$dst"; then
                cp "$f" "$dst"
                LFS_CHANGED=1
            fi
        done < <(find "$LFS_COMP_SRC" -type f -print0)
        # 清理目标端多出来的旧文件（板级组件为唯一源）
        while IFS= read -r -d '' f; do
            rel="${f#$LFS_COMP_DST/}"
            if [[ ! -f "$LFS_COMP_SRC/$rel" ]]; then
                rm -f "$f"
            fi
        done < <(find "$LFS_COMP_DST" -type f -print0)
        if [[ "$LFS_CHANGED" == "1" ]]; then
            info "  $LOCAL_COMP 组件有更新（已同步到工程根 components/）"
        else
            info "  $LOCAL_COMP 组件无变化"
        fi
    fi
done

# 依赖就绪标记（tmpfs，重启自动清空；详见下方"组件管理器联网策略"）
DEPS_CHECK_MARKER="$BOARD_WORK_DIR/deps_ok"

# ---- 预 reconfigure：下载 managed_components 依赖（首次编译时目录不存在）----
# 必须在项目文件同步之后：此时 main/ 里已有含 ESP32_WROOM_32U 的 Kconfig.projbuild
# 和 CMakeLists.txt，reconfigure 不会因板型不认而失败。
# 默认下载落点：IDF 固定下到工程 managed_components/，下载成功后立即回填保存到
# myesp32/组件备份/esp32_wroom_32u/（$BOARD_COMPS），作为后续离线恢复的权威副本。
if [[ "$NEED_DOWNLOAD" -gt 0 || ! -d "$PROJECT_DIR/managed_components/78__esp-wifi-connect" ]]; then
    info "组件备份缺 $NEED_DOWNLOAD 个或工程缺依赖，联网下载并按锁校正 ..."
    # 清掉工程里 hash 与锁不符的组件，逼 IDF 按 dependencies.lock 重新下载正确版本
    while read -r comp_name want_hash; do
        [[ -n "$comp_name" ]] || continue
        comp_dst="$PROJECT_DIR/managed_components/$comp_name"
        if [[ -d "$comp_dst" ]]; then
            have_hash="$(cat "$comp_dst/.component_hash" 2>/dev/null || true)"
            if [[ "$have_hash" != "$want_hash" ]]; then
                rm -rf "$comp_dst"
                info "移除工程中与锁不符的组件，待重下: $comp_name"
            fi
        fi
    done < "$COMP_MANIFEST"
    # 仅此时允许联网；权威板级锁文件不改，只临时修改本板工作副本。
    sed -i 's#\(registry_url: \)http://127\.0\.0\.1:9/#\1https://components.espressif.com/#' \
        "$PROJECT_DIR/dependencies.lock"
    IDF_COMPONENT_REGISTRY_URL="https://components.espressif.com" \
        run_ts idf.py -DCCACHE_ENABLE=1 reconfigure
    cp "$LOCK_SRC" "$PROJECT_DIR/dependencies.lock"
    if [[ ! -d "$PROJECT_DIR/managed_components/78__esp-wifi-connect" ]]; then
        error "依赖下载后仍找不到 managed_components/78__esp-wifi-connect，无法继续"
        exit 1
    fi
    # ---- 回填下载产物到默认组件备份目录（myesp32/组件备份/esp32_wroom_32u/）----
    # 以锁文件白名单 + component_hash 为准，只回填与锁一致的正确版本，
    # 并清理备份里多余/不符的残留，使备份 = 锁文件权威组件集（离线恢复的唯一源）。
    info "回填下载组件到默认备份目录: $BOARD_COMPS ..."
    mkdir -p "$BOARD_COMPS"
    SAVED=0
    while read -r comp_name want_hash; do
        [[ -n "$comp_name" ]] || continue
        comp_src="$PROJECT_DIR/managed_components/$comp_name"
        comp_dst="$BOARD_COMPS/$comp_name"
        have_hash="$(cat "$comp_src/.component_hash" 2>/dev/null || true)"
        if [[ "$have_hash" != "$want_hash" ]]; then
            warn "下载结果与锁不符，跳过回填: $comp_name"
            continue
        fi
        if [[ ! -d "$comp_dst" ]] || ! cmp -s "$comp_src/.component_hash" "$comp_dst/.component_hash"; then
            rm -rf "$comp_dst"
            cp -r "$comp_src" "$comp_dst"
            SAVED=$((SAVED + 1))
        fi
    done < "$COMP_MANIFEST"
    for comp_dst in "$BOARD_COMPS"/*; do
        [[ -d "$comp_dst" ]] || continue
        comp_name="$(basename "$comp_dst")"
        if ! grep -q "^${comp_name} " "$COMP_MANIFEST"; then
            rm -rf "$comp_dst"
        fi
    done
    info "默认备份已更新（本次回填 $SAVED 个，共 $(ls -1 "$BOARD_COMPS" | wc -l) 个）"
    echo "$(date '+%F %T') 依赖下载通过" > "$DEPS_CHECK_MARKER"
    info "依赖下载完成，已写入联网校验标记: $DEPS_CHECK_MARKER"
fi

# 【12-27】组件管理器联网策略：省掉"联网检测依赖"的全部时间。
# 联网检测（reconfigure 时逐个查官网有没有新版本）是最费时间的环节，且对构建
# 没有任何贡献：代码/版本/哈希全在本地 managed_components + dependencies.lock 里。
# 所以检测一律不联网（注册表指向本机拒绝端口 127.0.0.1:9，瞬间跳过）。
# 唯一需要联网的是依赖下载（上面那段：managed_components 缺失时，真实地址）。
# 本板 .build/deps_ok 标记记录依赖已就绪。
# 手动更新依赖版本时联网跑一次：
#   IDF_COMPONENT_REGISTRY_URL=https://api.components.espressif.com/ idf.py update-dependencies
export IDF_COMPONENT_API_TIMEOUT="${IDF_COMPONENT_API_TIMEOUT:-10}"
export IDF_COMPONENT_REGISTRY_URL="${IDF_COMPONENT_REGISTRY_URL:-http://127.0.0.1:9/}"
# 关键：环境可能设了 http_proxy（如 127.0.0.1:38007），会把 127.0.0.1:9 也代理掉，
# 代理返回 502 时 IDF 报 "Internal server error" 直接 FATAL（而不是走"连接拒绝→跳过检查"）。
# 给本机地址加 no_proxy，确保 127.0.0.1:9 是真正的连接拒绝，秒过离线检测。
export no_proxy="127.0.0.1,localhost${no_proxy:+,$no_proxy}"
export NO_PROXY="127.0.0.1,localhost${NO_PROXY:+,$NO_PROXY}"

# 【12-27 真凶修复】dependencies.lock 里每个组件都固化了官网地址
# （registry_url: https://components.espressif.com），is_solve_required 的逐组件
# 版本校验按这个固化地址真联网：实测单个查询约 1-2.5 秒 × 74 组件 ≈ 76 秒
# （历史构建日志 3s→79s、84s→165s 两大坑）。IDF_COMPONENT_REGISTRY_URL
# 环境变量覆盖不了它（组件源只认锁文件里的地址）。
# 处理：把锁文件里的 registry_url 一并指向本机拒绝端口，逐组件校验会在第一个
# 组件上瞬间失败、走"跳过检查"分支（约 1 秒）。锁定后回写也会保持这个地址。
# 注意：①只在离线策略生效时执行；②上面"依赖下载"段在本行之前，不受影响；
# ③真联网更新依赖用 idf.py update-dependencies（不经本脚本，锁文件不会被改）。
if [[ "$IDF_COMPONENT_REGISTRY_URL" == "http://127.0.0.1:9/" && -f "$PROJECT_DIR/dependencies.lock" ]] \
   && grep -q 'registry_url: https://components.espressif.com' "$PROJECT_DIR/dependencies.lock"; then
    sed -i 's#\(registry_url: \)https://components\.espressif\.com\(/\)\?#\1http://127.0.0.1:9/#' \
        "$PROJECT_DIR/dependencies.lock"
    info "已把 dependencies.lock 的组件地址指向本机拒绝端口（逐组件联网校验秒过）"
fi
if [[ ! -f "$DEPS_CHECK_MARKER" ]]; then
    echo "$(date '+%F %T') 依赖就绪，联网检测已省掉" > "$DEPS_CHECK_MARKER"
    info "依赖就绪（本地），联网检测已省掉，已写标记: $DEPS_CHECK_MARKER"
fi

# ---- 同步 wifi_config 修改文件到 managed_components（防官方覆盖丢失）----
# 铁律：板级目录是唯一源；这里逐个文件校验"源存在 + 复制成功"，任何一步失败都终止，
# 不再用 `|| true` 静默吞错（否则漏同步会静默沿用旧文件）。用 cmp 判断内容，只有内容
# 真变了才 cp，避免每次编译都刷新 mtime 导致组件/网页资源无谓重编。
WIFI_CONFIG_SRC="$SCRIPT_DIR/wifi_config"
WIFI_CONFIG_DST="$PROJECT_DIR/managed_components/78__esp-wifi-connect"
if [[ ! -d "$WIFI_CONFIG_SRC" ]]; then
    error "缺少板级 wifi_config 目录: $WIFI_CONFIG_SRC"
    exit 1
fi
info "同步 wifi_config 修改文件到 managed_components ..."
# 格式: 板级相对路径:组件目标子目录（空=组件根目录）
WIFI_SYNC_LIST=(
    "wifi_configuration_ap.cc:"
    "wifi_manager.cc:"
    "ssid_manager.cc:"
    "wifi_station.cc:"
    "dns_server.cc:"
    "wifi_config_group.cc:"
    "CMakeLists.txt:"
    "wifi_configuration.html:assets"
    "wifi_config_group.js:assets"
    "wifi_configuration_done.html:assets"
    "include/wifi_configuration_ap.h:"
    "include/wifi_manager.h:"
    "include/ssid_manager.h:"
    "include/wifi_station.h:"
    "include/dns_server.h:"
    "include/wifi_config_group.h:"
)
WIFI_SYNC_CHANGED=0
for item in "${WIFI_SYNC_LIST[@]}"; do
    rel="${item%%:*}"
    sub="${item#*:}"
    src="$WIFI_CONFIG_SRC/$rel"
    dstdir="$WIFI_CONFIG_DST${sub:+/$sub}"
    dst="$dstdir/$rel"
    if [[ ! -f "$src" ]]; then
        error "板级文件缺失，无法同步: $src"
        exit 1
    fi
    if [[ ! -d "$dstdir" ]]; then
        error "组件目标目录不存在: $dstdir（managed_components 是否完整？）"
        exit 1
    fi
    if [[ ! -f "$dst" ]] || ! cmp -s "$src" "$dst"; then
        if ! cp "$src" "$dst"; then
            error "同步失败: $src -> $dst"
            exit 1
        fi
        info "  同步: $rel -> ${sub:-组件根目录}"
        WIFI_SYNC_CHANGED=1
    fi
done
if [[ "$WIFI_SYNC_CHANGED" == "1" ]]; then
    info "  wifi_config 有更新（已同步）"
else
    info "  wifi_config 无变化（无需覆盖）"
fi

# ---- 压缩网页资源（每次编译都重新 gzip -9）----
# 配网页 170KB 直接走 lwIP/HTTP 发送要好几秒，且 httpd 单任务发送时
# 其它请求全被堵住 → 连上 WiFi 后配置页打开慢/打不开。这里每次编译前用 gzip -9 -n
# 重新生成 .gz（HTML 170KB→约 43KB、JS 15KB→约 3.7KB），固件内嵌入并在响应带
# Content-Encoding: gzip，由浏览器自动解压；-n 不写时间戳保证可复现。
info "压缩网页资源（gzip -9；内容没变则不动 .gz，避免触发重编）..."
COMPONENT_DIR="managed_components/78__esp-wifi-connect"
ASSET_DIR="$COMPONENT_DIR/assets"
if ! command -v gzip >/dev/null 2>&1; then
    error "找不到 gzip 命令，无法压缩网页资源"
    exit 1
fi
for f in wifi_configuration.html wifi_configuration_done.html wifi_config_group.js; do
    if [[ ! -f "$ASSET_DIR/$f" ]]; then
        error "缺少网页资源: $ASSET_DIR/$f"
        exit 1
    fi
    gzip -9 -n -c "$ASSET_DIR/$f" > "$ASSET_DIR/$f.gz.tmp"
    if [[ -f "$ASSET_DIR/$f.gz" ]] && cmp -s "$ASSET_DIR/$f.gz.tmp" "$ASSET_DIR/$f.gz"; then
        rm -f "$ASSET_DIR/$f.gz.tmp"
        info "  $f: 未变化"
    else
        mv "$ASSET_DIR/$f.gz.tmp" "$ASSET_DIR/$f.gz"
        info "  $f: $(stat -c %s "$ASSET_DIR/$f") → $(stat -c %s "$ASSET_DIR/$f.gz") 字节"
    fi
done

# ---- build 缓存 target 守卫：sdkconfig 与 build/CMakeCache target 不符时清 build ----
if [[ -f "$PROJECT_DIR/build/CMakeCache.txt" ]]; then
    CACHE_TARGET=$(grep -m1 "CONFIG_IDF_TARGET" "$PROJECT_DIR/build/CMakeCache.txt" | head -1 || true)
    if [[ -n "$CACHE_TARGET" && "$CACHE_TARGET" != *"${TARGET_WANT}"* ]]; then
        info "build 缓存 target（${CACHE_TARGET}）与 sdkconfig（${TARGET_WANT}）不符，清理 build ..."
        rm -rf "$PROJECT_DIR/build"
    fi
fi

# x509 证书包由 ESP-IDF 官方脚本在独立 build 目录生成，不再写 0 字节占位文件。
# ---- 快速路径：sdkconfig 已含全部关键配置则跳过 reconfigure（省 30-60 秒）----
# 检查板型 + 唤醒词 + 语言 + 控制台四项都在 sdkconfig 里且值正确。
# 如果都对，源文件也没变（上面 cmp -s 已保证），直接 ninja 增量编译。
NEED_RECONFIGURE=1
if grep -q "^${BOARD_SYMBOL}=y$" sdkconfig 2>/dev/null \
   && grep -q "^CONFIG_WAKE_WORD_DISABLED=y$" sdkconfig 2>/dev/null \
   && grep -q "^CONFIG_LANGUAGE_ZH_CN=y$" sdkconfig 2>/dev/null \
   && grep -q "^CONFIG_ESP_CONSOLE_UART_DEFAULT=y$" sdkconfig 2>/dev/null \
   && grep -q "^CONFIG_LITTLEFS_MAX_PARTITIONS=" sdkconfig 2>/dev/null \
   && grep -q "^CONFIG_BT_ENABLED=y$" sdkconfig 2>/dev/null \
   && [[ -f "$PROJECT_DIR/build/CMakeCache.txt" ]]; then
    NEED_RECONFIGURE=0
    info "sdkconfig 配置完整（板型/唤醒词禁用/语言/控制台），跳过 reconfigure 直接编译 ..."
fi

if [[ "$NEED_RECONFIGURE" == "1" ]]; then
    info "运行 idf.py reconfigure ..."
    run_ts idf.py -DCCACHE_ENABLE=1 reconfigure

    # ---- 板型注入夹在 reconfigure 与 build 之间 ----
    BOARD_COUNT=$(grep -c "^CONFIG_BOARD_TYPE_.*=y" sdkconfig || true)
    if [[ "$BOARD_COUNT" == "1" && "$(grep "^CONFIG_BOARD_TYPE_.*=y" sdkconfig)" == "${BOARD_SYMBOL}=y" ]]; then
        info "板型已注入: ${BOARD_SYMBOL}=y（唯一）"
    else
        error "修正板型注入（现有 ${BOARD_COUNT} 个板型行，注入 ${BOARD_SYMBOL}）..."
        sed -i "/^CONFIG_BOARD_TYPE_/d" sdkconfig
        echo "${BOARD_SYMBOL}=y" >> sdkconfig
        info "已注入 ${BOARD_SYMBOL}=y"
    fi

    # ---- 唤醒词注入夹在 reconfigure 与 build 之间 ----
    # classic ESP32 无 PSRAM：Kconfig 限制 USE_ESP_WAKE_WORD 仅允许
    # C3/C5/C6 或 (ESP32 && SPIRAM)，故本板固定 WAKE_WORD_DISABLED，
    # 通过 BOOT 键触发对话（不含离线语音唤醒）。
    if grep -q "^CONFIG_WAKE_WORD_DISABLED=y$" sdkconfig \
       && ! grep -q '^CONFIG_USE_ESP_WAKE_WORD=y$' sdkconfig \
       && ! grep -q '^CONFIG_USE_AFE_WAKE_WORD=y$' sdkconfig \
       && ! grep -q '^CONFIG_USE_CUSTOM_WAKE_WORD=y$' sdkconfig; then
        info "唤醒词已就绪: CONFIG_WAKE_WORD_DISABLED=y（唯一），不重写 sdkconfig"
    else
        sed -i '/^CONFIG_WAKE_WORD_DISABLED=y$/d' sdkconfig
        sed -i '/^# CONFIG_WAKE_WORD_DISABLED is not set$/d' sdkconfig
        sed -i '/^CONFIG_USE_AFE_WAKE_WORD=y$/d' sdkconfig
        sed -i '/^# CONFIG_USE_AFE_WAKE_WORD is not set$/d' sdkconfig
        sed -i '/^CONFIG_USE_ESP_WAKE_WORD=y$/d' sdkconfig
        sed -i '/^# CONFIG_USE_ESP_WAKE_WORD is not set$/d' sdkconfig
        sed -i '/^CONFIG_USE_CUSTOM_WAKE_WORD=y$/d' sdkconfig
        sed -i '/^# CONFIG_USE_CUSTOM_WAKE_WORD is not set$/d' sdkconfig
        echo "CONFIG_WAKE_WORD_DISABLED=y" >> sdkconfig
        info "唤醒词已注入: CONFIG_WAKE_WORD_DISABLED=y"
    fi

    # ---- 语言/控制台最终校验 ----
    if ! grep -q "^CONFIG_WAKE_WORD_DISABLED=y$" sdkconfig; then
        error "唤醒词配置在 reconfigure 后丢失（应为 WAKE_WORD_DISABLED）"
        exit 1
    fi
    if ! grep -q "^CONFIG_LANGUAGE_ZH_CN=y$" sdkconfig || ! grep -q "^CONFIG_ESP_CONSOLE_UART_DEFAULT=y$" sdkconfig; then
        error "语言/控制台配置在 reconfigure 后丢失（应为简体中文 + UART0）"
        exit 1
    fi
    info "最终校验通过：唤醒词=禁用 / 语言=简体中文 / 控制台=UART0"
else
    # 快速路径：配置已完整，只做轻量校验（不 reconfigure、不注入）
    info "快速路径：板型=${BOARD_SYMBOL} / 唤醒词=禁用 / 语言=简体中文 / 控制台=UART0"
fi

# ---- LVGL 内存池守卫：无 PSRAM，绝不能用 1MB builtin TLSF 静态池 ----
# 该池会编成 .dram0.bss[0x100000] 数组，直接撑爆内部 DRAM。
# 与项目官方 scripts/build.py 的 _NO_SPIRAM_LVGL_OPTIONS 一致：无 PSRAM 板用 CLIB malloc。
if grep -q "^CONFIG_LV_USE_BUILTIN_MALLOC=y$" sdkconfig \
   || ! grep -q "^CONFIG_LV_USE_CLIB_MALLOC=y$" sdkconfig; then
    warn "LVGL 内存池为 builtin(1MB 静态池)，无 PSRAM 会溢出 DRAM，自动切 CLIB_MALLOC"
    sed -i 's/^CONFIG_LV_USE_BUILTIN_MALLOC=y$/# CONFIG_LV_USE_BUILTIN_MALLOC is not set/' sdkconfig
    if grep -q "^# CONFIG_LV_USE_CLIB_MALLOC is not set$" sdkconfig; then
        sed -i 's/^# CONFIG_LV_USE_CLIB_MALLOC is not set$/CONFIG_LV_USE_CLIB_MALLOC=y/' sdkconfig
    elif ! grep -q "^CONFIG_LV_USE_CLIB_MALLOC=" sdkconfig; then
        echo "CONFIG_LV_USE_CLIB_MALLOC=y" >> sdkconfig
    fi
fi
if grep -q "^CONFIG_LV_MEM_SIZE_KILOBYTES=1024$" sdkconfig; then
    sed -i 's/^CONFIG_LV_MEM_SIZE_KILOBYTES=1024$/CONFIG_LV_MEM_SIZE_KILOBYTES=32/' sdkconfig
fi
info "LVGL 内存池检查通过：CONFIG_LV_USE_CLIB_MALLOC=y（无 1MB 静态 pool）"

# 多线程编译：ESP-IDF 6.1 的 idf.py 在 Ninja 下只有设了 IDF_PY_BUILD_JOBS
# 才会向 ninja 传 -j；不设则并行度上不去（实测只跑 ~2 任务、loadavg≈2）。
# 按 CPU 核数拉满，把多核吃满。
BUILD_JOBS=$(nproc 2>/dev/null || echo 8)
export IDF_PY_BUILD_JOBS="$BUILD_JOBS"
# 【12-27】启用 ccache：本机已装 4.12.3；-DCCACHE_ENABLE=1 会写进 CMakeCache，
# 快速路径的 ninja 增量编译同样继承。首次编译填缓存不快，第二次起大幅提速。
info "开始编译（全量约 2050 任务，-j $BUILD_JOBS 多线程，ccache 已启用）..."
info "逐行时间戳日志: $BUILD_TS_LOG（排查“卡在哪一步”用）"
run_ts idf.py -DCCACHE_ENABLE=1 build

# ---- 验证板子真编译进去 ----
info "验证板型代码是否编入固件 ..."
COUNT=$(grep -c "Esp32Wroom32uBoard" build/xiaozhi.bin || true)
if [[ "$COUNT" -gt 0 ]]; then
    info "验证通过: Esp32Wroom32uBoard 出现 ${COUNT} 次"
else
    error "验证失败: Esp32Wroom32uBoard 未找到！板型没编进去"
    error "请检查 sdkconfig 板型注入是否生效"
    exit 1
fi

# ---- 构建成功：把 kconfig 归一化后的 sdkconfig 回写板级目录（保持唯一源）----
# reconfigure/注入会让工程根 sdkconfig 重新排序归一化；不回写的话下次构建
# 会因内容不一致再同步、再重配，快速路径永远不生效。回写后下次构建直连增量。
if ! cmp -s "$PROJECT_DIR/sdkconfig" "$SCRIPT_DIR/sdkconfig"; then
    cp "$PROJECT_DIR/sdkconfig" "$SCRIPT_DIR/sdkconfig"
    info "已回写板级 sdkconfig（kconfig 归一化后）"
fi

# ---- 生成全量合并包（bootloader + partition + app + assets 一键烧录）----
info "生成全量合并包 ..."
idf.py merge-bin
MERGED_RAW="build/merged-binary.bin"
if [[ ! -f "$MERGED_RAW" ]]; then
    error "merged-binary.bin 未生成！"
    exit 1
fi

# 按 flash 大小用 0xFF 补齐到整片（4MB=4194304 字节，8MB/16MB 同理）。
# idf.py merge-bin 只输出到最后一个分区的末尾，不会补到整片大小；
# 不补齐的话超出部分残留旧数据，也不符合“整片镜像”的约定。
case "$FLASH_SIZE" in
    4MB)  FLASH_BYTES=4194304 ;;
    8MB)  FLASH_BYTES=8388608 ;;
    16MB) FLASH_BYTES=16777216 ;;
    32MB) FLASH_BYTES=33554432 ;;
    *)    FLASH_BYTES=4194304 ;;
esac
MERGED_SRC="build/${MERGED_NAME}"
info "补齐全量包到整片 ${FLASH_SIZE}（${FLASH_BYTES} 字节，0xFF 填充）..."
python3 - "$MERGED_RAW" "$MERGED_SRC" "$FLASH_BYTES" <<'PY'
import sys
src, dst, size = sys.argv[1], sys.argv[2], int(sys.argv[3])
data = open(src, 'rb').read()
if len(data) > size:
    sys.stderr.write(f"[ERROR] 合并包 {len(data)} 字节超过 flash 容量 {size} 字节\n")
    sys.exit(1)
padded = data + b'\xff' * (size - len(data))
open(dst, 'wb').write(padded)
print(f"  raw={len(data)} padded={len(padded)} fill={len(padded)-len(data)}")
PY

# ---- 输出 5 个产物到本板 out/<FLASH_SIZE>/ ----
FW_SRC="build/xiaozhi.bin"
ASSETS_SRC="build/generated_assets.bin"
BOOTLOADER_SRC="build/bootloader/bootloader.bin"
PARTITION_SRC="build/partition_table/partition-table.bin"

info "输出 5 个产物 → out/<FLASH_SIZE>/ ..."
mkdir -p "$OUT_FW_DIR"
cp "$BOOTLOADER_SRC" "$OUT_FW_DIR/$BOOTLOADER_NAME"
cp "$PARTITION_SRC"  "$OUT_FW_DIR/$PARTITION_NAME"
cp "$FW_SRC"         "$OUT_FW_DIR/$FW_NAME"
cp "$ASSETS_SRC"     "$OUT_FW_DIR/$ASSETS_NAME"
cp "$MERGED_SRC"     "$OUT_FW_DIR/$MERGED_NAME"

# ---- 分发全量包（仅本板文件；同名板型包更新，不删除其他产物）----
# 磁盘未挂载/目录不存在时跳过并告警，不影响本板 out/ 与独立构建。
DIST_COUNT=0
for dist_dir in "${DIST_DIRS[@]}"; do
    if [[ ! -d "$dist_dir" ]]; then
        warn "分发目录不存在，跳过: $dist_dir"
        continue
    fi
    dist_file="$dist_dir/$MERGED_NAME"
    cp "$OUT_FW_DIR/$MERGED_NAME" "$dist_file.tmp"
    mv "$dist_file.tmp" "$dist_file"
    if ! cmp -s "$OUT_FW_DIR/$MERGED_NAME" "$dist_file"; then
        error "分发校验失败: $dist_file"
        exit 1
    fi
    info "已分发并校验: $dist_file"
    DIST_COUNT=$((DIST_COUNT + 1))
done
if [[ "$DIST_COUNT" -eq 0 ]]; then
    warn "两个分发目录均不可用，本次固件仅保留在 $OUT_FW_DIR/"
fi

# ---- 烧录模式 ----
if [[ "${1:-}" == "flash" ]]; then
    PORT="${2:-}"
    if [[ -z "$PORT" ]]; then
        error "请指定串口: ./build.sh flash /dev/ttyUSB0"
        exit 1
    fi
    # 高波特率（idf.py 默认 921600，实际常协商到 912600）切速后易失联：
    # "Unable to verify flash chip connection (No more data to read from the serial port)"。
    # 已实测 460800 烧录成功，作为默认值；如需更稳可用 FLASH_BAUD=115200 覆盖。
    FLASH_BAUD="${FLASH_BAUD:-460800}"
    info "烧录全量包到 $PORT (0x0 整片, baud=$FLASH_BAUD) ..."
    idf.py -p "$PORT" -b "$FLASH_BAUD" write_flash 0x0 "$OUT_FW_DIR/$MERGED_NAME"
    info "烧录完成！"
fi

# ---- sdkconfig 还原策略 ----
# 本脚本不还原 sdkconfig：构建成功时脚本写入的修正（板型/语言/控制台/WiFi 缓冲/
# 分区/socket 等）就是应保持的真实配置；若构建中途失败，sdkconfig 会停留在半修改状态，
# 重新运行本脚本会幂等重做全部修正，无需手动干预。之前声称的“EXIT trap 快照恢复”并不存在。

# ---- 汇总 ----
echo ""
echo "============================================"
info "编译完成！"
echo "  flash 大小:  $FLASH_SIZE"
echo "  输出目录:    $OUT_FW_DIR/（5 个产物）"
echo "    1. $BOOTLOADER_NAME  ($(du -h "$BOOTLOADER_SRC" | awk '{print $1}'))  bootloader"
echo "    2. $PARTITION_NAME   ($(du -h "$PARTITION_SRC" | awk '{print $1}'))  partition-table"
echo "    3. $FW_NAME          ($(du -h "$FW_SRC" | awk '{print $1}'))  app"
echo "    4. $ASSETS_NAME      ($(du -h "$ASSETS_SRC" | awk '{print $1}'))  assets"
echo "    5. $MERGED_NAME      ($(du -h "$MERGED_SRC" | awk '{print $1}'))  全量包（一键烧录 0x0）"
echo "============================================"
