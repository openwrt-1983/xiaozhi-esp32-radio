#!/bin/sh
# CGI: 保存 ASR 参数（POST JSON）→ 写 /etc/config/radio_asr
CONTENT=$(cat)

beam=$(echo "$CONTENT" | sed -n 's/.*"beam"[[:space:]]*:[[:space:]]*"\([0-9]*\)".*/\1/p')
threads=$(echo "$CONTENT" | sed -n 's/.*"threads"[[:space:]]*:[[:space:]]*"\([0-9]*\)".*/\1/p')
maxtime=$(echo "$CONTENT" | sed -n 's/.*"maxtime"[[:space:]]*:[[:space:]]*"\([0-9]*\)".*/\1/p')
lang=$(echo "$CONTENT" | sed -n 's/.*"language"[[:space:]]*:[[:space:]]*"\([a-z]*\)".*/\1/p')
model=$(echo "$CONTENT" | sed -n 's/.*"model"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p')
temp=$(echo "$CONTENT" | sed -n 's/.*"temperature"[[:space:]]*:[[:space:]]*"\([0-9.]*\)".*/\1/p')
ethold=$(echo "$CONTENT" | sed -n 's/.*"entropy_thold"[[:space:]]*:[[:space:]]*"\([0-9.]*\)".*/\1/p')
no_ts=$(echo "$CONTENT" | sed -n 's/.*"no_timestamps"[[:space:]]*:[[:space:]]*"\([01]\)".*/\1/p')
translate=$(echo "$CONTENT" | sed -n 's/.*"translate"[[:space:]]*:[[:space:]]*"\([01]\)".*/\1/p')
autostart=$(echo "$CONTENT" | sed -n 's/.*"autostart"[[:space:]]*:[[:space:]]*"\([01]\)".*/\1/p')

[ -z "$beam" ] && beam=1
[ -z "$threads" ] && threads=2
[ -z "$maxtime" ] && maxtime=5
[ -z "$lang" ] && lang=zh
[ -z "$model" ] && model=/opt/asr/ggml-tiny.bin
[ -z "$temp" ] && temp=0
[ -z "$ethold" ] && ethold=2.4
[ -z "$no_ts" ] && no_ts=1
[ -z "$translate" ] && translate=0
[ -z "$autostart" ] && autostart=0

cat > /etc/config/radio_asr <<EOF
config radio_asr 'main'
    option model '$model'
    option beam '$beam'
    option threads '$threads'
    option maxtime '$maxtime'
    option language '$lang'
    option temperature '$temp'
    option entropy_thold '$ethold'
    option no_timestamps '$no_ts'
    option translate '$translate'
    option autostart '$autostart'
EOF

echo "Content-Type: application/json"
echo ""
echo '{"ok":true}'
