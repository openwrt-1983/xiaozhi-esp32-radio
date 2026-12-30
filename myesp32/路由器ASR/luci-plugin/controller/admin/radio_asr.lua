module("luci.controller.admin.radio_asr", package.seeall)

function index()
    -- CBI 表单页（自动从 model/cbi/radio_asr.lua 生成 HTML）
    entry({"admin", "network", "radio_asr"},
        cbi("radio_asr"), _("ASR 设置"), 40)
    -- 服务控制
    entry({"admin", "network", "radio_asr", "status"},
        call("status"), _("Status"))
    entry({"admin", "network", "radio_asr", "restart"},
        call("restart"), _("Apply"))
end

function status()
    local fs = require "nixio.fs"
    local uci = require "luci.model.uci".cursor()
    local model = uci:get("radio_asr", "main", "model") or "/opt/asr/ggml-tiny.bin"
    local running = fs.access("/var/run/radio_asr.pid") and true or false
    luci.http.prepare_content("application/json")
    luci.http.write('{"running":' .. tostring(running) .. ',"model":"' .. model .. '"}')
end

function restart()
    local sys = require "luci.sys"
    sys.call("/etc/init.d/radio-asr restart")
    luci.http.redirect("admin/network/radio_asr")
end
