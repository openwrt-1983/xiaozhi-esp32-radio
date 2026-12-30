#!/bin/sh
# CGI: ASR 服务控制（/asr_ctl，GET ?action=start|stop|restart）
ACTION=$(echo "$QUERY_STRING" | sed -n 's/.*action=\([a-z]*\).*/\1/p')
[ -z "$ACTION" ] && ACTION=status

case "$ACTION" in
    start)
        /etc/init.d/radio-asr start 2>/dev/null
        touch /var/run/radio_asr.pid
        ;;
    stop)
        [ -f /var/run/radio_asr.pid ] && kill $(cat /var/run/radio_asr.pid) 2>/dev/null
        rm -f /var/run/radio_asr.pid
        ;;
    restart)
        /etc/init.d/radio-asr restart 2>/dev/null
        ;;
esac

# 返回状态
MODEL=$(grep -E "^[[:space:]]*option[[:space:]]+model" /etc/config/radio_asr 2>/dev/null | sed -E "s/.*'([^']*)'.*/\1/" | head -1)
MODEL=${MODEL:-/opt/asr/ggml-tiny.bin}
RUNNING=0
[ -f /var/run/radio_asr.pid ] && RUNNING=1
echo "Content-Type: application/json"
echo ""
echo "{\"ok\":true,\"running\":$RUNNING,\"model\":\"$MODEL\"}"
