-- LuCI CBI model: Radio ASR settings form
-- whisper.cpp ASR 参数表单（中文直排，OP21~OP24 全兼容）

m = Map("radio_asr", translate("Radio ASR 设置"))

s = m:section(TypedSection, "radio_asr", translate("whisper.cpp ASR"))
s.anonymous = true
s.addremove = false

-- ===== 核心速度参数（实测数据标注） =====

beam = s:option(Value, "beam", translate("Beam size（束搜索宽度）"))
beam.default = "1"
beam.datatype = "range(1,5)"
beam.description = translate("束搜索宽度。1=贪心解码（实测最快 20.9s，命令场景质量无损）；调大更准但更慢。")

threads = s:option(Value, "threads", translate("CPU threads（CPU 线程数）"))
threads.default = "2"
threads.datatype = "range(1,8)"
threads.description = translate("CPU 线程数。2=实测最优；4 反而慢一倍（41.2s vs 20.9s，J4125 多核效率差）——高配机器可试 4。")

maxtime = s:option(Value, "maxtime", translate("Audio max seconds（音频最长秒数）"))
maxtime.default = "5"
maxtime.datatype = "uinteger"
maxtime.description = translate("音频截断到 N 秒再识别（实测提速关键：21s→约12s）。0=不限制。命令式语音短，5 秒足够。")

-- ===== 识别质量参数 =====

lang = s:option(ListValue, "language", translate("Language（识别语言）"))
lang:value("zh", "中文")
lang:value("en", "英文")
lang:value("auto", "自动")
lang.default = "zh"
lang.description = translate("识别语言。自动=whisper 自动检测。")

model = s:option(Value, "model", translate("Model path（模型路径）"))
model.default = "/opt/asr/ggml-tiny.bin"
model.description = translate("whisper 模型文件路径。换 ggml-base.bin（74M）更准更慢；换 ggml-medium.bin 更准但 J4125 跑不动。")

-- ===== 输出参数 =====

no_timestamps = s:option(Flag, "no_timestamps", translate("no_timestamps（不含时间戳）"))
no_timestamps.default = "1"
no_timestamps.description = translate("输出不含时间戳（命令解析不需要时间戳，省输出）。")

tr_en = s:option(Flag, "translate", translate("Translate to English（翻译成英文）"))
tr_en.default = "0"
tr_en.description = translate("识别结果翻译成英文（默认关）。")

-- ===== 服务控制 =====

autostart = s:option(Flag, "autostart", translate("autostart（开机自启）"))
autostart.default = "0"
autostart.description = translate("procd 服务开机自启（需要 /etc/init.d/radio-asr 已部署）。")

return m
