# 路由器本地 ASR（whisper.cpp tiny）

跑在 OP 路由器（iStoreOS x86_64，J4125 四核 + 4G 内存）上的离线语音识别，
给收音机"自由句子语音输入"备用（固定命令场景用浏览器 Web Speech API 就够）。

## 目录内容

| 文件/目录 | 说明 |
|------|------|
| whisper-cli | 静态编译二进制（5.7MB，libc 静态链入，musl 系统可直接跑） |
| ggml-tiny.bin | whisper tiny 模型（74MB）——**不在 git 里**（超 GitHub
      单文件 50MB 推送限制），从本仓库 Release 下载：
      https://github.com/openwrt-1983/xiaozhi-esp32-radio/releases/download/
      router-asr-models/ggml-tiny.bin |
| whisper.cpp-src/ | whisper.cpp 完整源码（去掉 build/ 编译产物），改代码/升级用 |
| test_cn.wav / test_cn.mp3 | 测试音频（"播放第3个电台"，16kHz） |

## 详细搭建（从零到跑通）

### 1. 本机编译静态二进制（源码在 whisper.cpp-src/）

```bash
cd whisper.cpp-src
cmake -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF \
  -DWHISPER_OPENMP=OFF -DCMAKE_EXE_LINKER_FLAGS="-static" \
  -DGGML_NATIVE=OFF
# GGML_NATIVE=OFF 必须！native 编译的二进制在 J4125 上 Illegal instruction
cmake --build build --config Release -j 16 --target whisper-cli
# 产物：build/bin/whisper-cli（静态 ELF，musl 系统可直接跑）
```

### 2. 上传路由器（路由器 SSH root 密码登录）

```bash
# 电脑上传（二进制 + 模型 + 测试音频）
scp whisper-cli root@<路由器IP>:/opt/asr/
# 模型从 Release 下载（git 里放不下）：
curl -sL -o ggml-tiny.bin \
  https://github.com/openwrt-1983/xiaozhi-esp32-radio/releases/download/router-asr-models/ggml-tiny.bin
scp ggml-tiny.bin root@<路由器IP>:/opt/asr/
scp test_cn.wav root@<路由器IP>:/opt/asr/
# 路由器上赋权
ssh root@<路由器IP> 'chmod +x /opt/asr/whisper-cli'
```

### 3. 实测

```bash
ssh root@<路由器IP>
cd /opt/asr
./whisper-cli -m ggml-tiny.bin -f test_cn.wav -l zh
```

实测结果（2026-12-22，J4125）：
- 识别文本：`播放第三個電台`（语义正确；tiny 模型输出繁体字，
  不影响"第 N 个"正则解析）
- 速度（2.3s 音频）：默认 22.5s → **beam=1 + 线程 2：20.9s（最优组合）**
  - beam search（默认 5）→ 贪心解码（beam=1）：22.5s → 20.9s，命令场景质量无损
  - **线程 4 反而慢一倍（41.2s）**——J4125 多核效率差，别开多线程
- **提速关键：限制说话时长**——encode 时间跟音频长度成正比，
  输入砍到前 5 秒，20.9s → 约 12s；命令式语音本来就短，5 秒上限足够
- 推荐调用：`whisper-cli -m ggml-tiny.bin -f audio.wav -l zh -bs 1`
  （音频先截断到 ≤5 秒再喂）
- 内存：模型加载约 100-150MB，4G 内存路由器富余

### 4. （可选）开机自启 + 常驻服务

OpenWrt 用 procd 托管（参考 /etc/init.d/ 现有服务写法）：

```bash
# /etc/init.d/radio-asr 里写启动脚本：cd /opt/asr && ./whisper-cli \
#   -m ggml-tiny.bin -f /dev/stdin -l zh（按需改成自己的调用形态）
# chmod +x /etc/init.d/radio-asr
# /etc/init.d/radio-asr enable
```

## 设置页两种方式（都已部署，2026-12-22）

**方式一：LuCI 菜单（登录 LuCI 后）**
- 位置：LuCI 管理页 → Network 菜单 → Radio ASR
- 实现：LuCI 插件（luci-plugin/controller/admin/radio_asr.lua +
  luci-plugin/radio_asr.lua CBI 模型），HTML 由 CBI 自动生成
- 踩坑记录（2026-12-23 真机排障结论）：
  - 控制器用 cbi("radio_asr")，模型文件必须叫 radio_asr.lua（跟 cbi 参数一致）
  - **必须随插件部署视图模板** `luci-plugin/view/cbi/admin_radio_asr.htm`（内容：cbi.load + map:render，
    传 firstmap/readable/writable/state），缺它页面报 Failed to load template 'cbi/admin_radio_asr'
  - 模型文件三个坑：①用 `Map(...)` 不是 `MapAgent(...)`（LuCI 无此函数）；
    ②选项变量名别用 `translate`（撞 `translate()` 函数，赋值后再调就报 a table value）；
    ③文件结尾必须 `return m`（cbi.load 靠返回值拿地图）
  - 改参数 = 改 lua 模型文件（luci-plugin/radio_asr.lua）
- **中文显示（已定）**：模型文件直接写中文字符串（translate("中文")，无翻译目录时原样返回），
  不依赖 .po/.lmo 翻译文件，OP21~OP24 全部直接显示中文，无需编译翻译目录
- 想要英文/多语言时：把 translate("中文") 改回 translate("English source")，
  再提供对应 .po 文件编译成 .lmo 放 /usr/lib/lua/luci/i18n/（编译工具 po2lmo，
  iStoreOS 上没有需本地编译）
- **部署/更新插件后必须清缓存**（2026-12-23 真机踩坑）：iStoreOS 的
  LuCI 开了 ccache（/etc/config/luci: ccache enable '1'），模块字节码缓存在
  **/tmp/luci-modulecache**（键=模块名，不含 mtime）——改了插件文件不清这个缓存，
  路由器会继续跑旧代码！部署步骤：`rm -rf /tmp/luci-modulecache /tmp/luci-indexcache.*`
  然后 `/etc/init.d/uhttpd restart`。同理 dispatcher.lua 等 LuCI 自身文件改动也要清
- **OP21~OP24 兼容**（2026-12-23 审计）：插件只用标准 LuCI API（entry/cbi/call 控制器、
  Map/TypedSection/Value/Flag 模型、cbi.load+render 模板、procd init、POSIX sh CGI），
  无版本敏感写法，OP21（OpenWrt 21.02）到 OP24 均可使用；页面走标准 cbi 流（表单+
  Save&Apply 由 LuCI 通用机制处理，与自带应用一致）
- 实测：控制器加载 ✓（踩坑：控制器文件必须放 controller/admin/ 子目录，
  module 名 luci.controller.admin.radio_asr 对应路径；平铺会被 dispatcher 拒）
- 未登录访问 admin 页返回 404 是正常行为（跟其他 admin 页一致），登录后可见

**方式二：独立网页（免登录，浏览器直接开）**
- 地址：`http://<路由器IP>/asr.html`（手机优先深色页）
- 保存接口：`/cgi-bin/asr_save.cgi`；状态：`/cgi-bin/asr_status.cgi`
- **服务控制**：`/cgi-bin/asr_ctl.cgi?action=start|stop|restart`（页面有
  启动/停止/重启三个按钮，状态每 10 秒自动刷新）
- 文件在 `web/` 目录；部署 = scp 到 /www/（页面）和 /www/cgi-bin/（CGI）

两种方式共用同一份配置（/etc/config/radio_asr），互相联通。

路由器自带 uhttpd（LuCI 的 Web 服务器，80 端口常驻）直接托管，**不用额外服务**：

- 页面：`http://<路由器IP>/asr.html`（手机优先深色页：beam/线程/最长秒数/语言/模型/自启）
- 保存接口：`/cgi-bin/asr_save.cgi`（POST JSON → 写 /etc/config/radio_asr）
- 状态接口：`/cgi-bin/asr_status.cgi`（页面显示服务状态）
- 实测：页面打开 ✓、状态查询 ✓、保存参数 ✓（配置正确写入）
- 文件在 `web/` 目录；部署 = scp 到路由器 /www/（页面）和 /www/cgi-bin/（CGI）
- 注意：路由器 busybox **没有 httpd applet**（实测 applet not found），
  别用 busybox httpd 方案，直接走 uhttpd（80 端口）

## 已知限制

- tiny 模型输出繁体/错字，短句命令识别够用，自由对话质量一般
- 想更快/更准：换 base 模型（74M，74MB）或 sherpa-onnx streaming zipformer
  （CPU 实时流式，预计 2-5 秒，比 whisper 快一个量级，待实测）
- 静态二进制绕开了 OpenWrt musl libc 问题（Python wheel 那套走不通的路）
- 修改源码后记得重新编译（步骤 1），GGML_NATIVE=OFF 保持不变

> AI生成
