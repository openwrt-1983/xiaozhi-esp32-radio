#!/bin/sh
# CGI: ASR 服务状态查询（/asr_status）
MODEL=$(grep -E "^[[:space:]]*option[[:space:]]+model" /etc/config/radio_asr 2>/dev/null | sed -E "s/.*'([^']*)'.*/\1/" | head -1)
MODEL=${MODEL:-/opt/asr/ggml-tiny.bin}
BEAM=$(grep -E "^[[:space:]]*option[[:space:]]+beam" /etc/config/radio_asr 2>/dev/null | sed -E "s/.*'([^']*)'.*/\1/" | head -1)
BEAM=${BEAM:-1}
THREADS=$(grep -E "^[[:space:]]*option[[:space:]]+threads" /etc/config/radio_asr 2>/dev/null | sed -E "s/.*'([^']*)'.*/\1/" | head -1)
THREADS=${THREADS:-2}
MAXTIME=$(grep -E "^[[:space:]]*option[[:space:]]+maxtime" /etc/config/radio_asr 2>/dev/null | sed -E "s/.*'([^']*)'.*/\1/" | head -1)
MAXTIME=${MAXTIME:-5}
RUNNING=0
[ -f /var/run/radio_asr.pid ] && RUNNING=1
echo "Content-Type: application/json"
echo ""
echo "{\"running\":$RUNNING,\"model\":\"$MODEL\",\"beam\":\"$BEAM\",\"threads\":\"$THREADS\",\"maxtime\":\"$MAXTIME\"}"
