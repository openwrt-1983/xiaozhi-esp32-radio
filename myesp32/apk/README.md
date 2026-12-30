# 小智收音机 APK（手机控制台 · WebView 套壳）

手机 App 打开 → 全自动匹配局域网小智板子 → WebView 直接加载板子的 Web 配置页
（板子自己托管 `wifi_configuration.html`，App 只是壳 + 自动发现；发现失败降级手动输入 IP）。

## 结构
```
apk/
├── app/src/main/
│   ├── assets/                        ← 网页资产稳定副本（340K，从 managed_components 拷来，
│   │                                   组件更新会覆盖原件，别直接依赖组件路径）
│   │   ├── wifi_configuration.html    ← 配网页（与固件编译进 flash 的同一份）
│   │   ├── wifi_config_group.js      ← advanced.js 对应文件（板子托管时按原名提供）
│   │   └── ap*.png/jpg               ← BluFi 配网引导图
│   ├── java/com/xiaozhi/radio/
│   │   ├── MainActivity.kt            ← WebView 壳 + 发现/手动降级
│   │   └── BoardDiscovery.kt         ← UDP 局域网发现（0x02 广播 / 0x03 应答，
│   │                                   协议帧对齐 main/protocols/udp_probe.h）
│   ├── AndroidManifest.xml           ← INTERNET + 明文 http（局域网）
│   └── res/values/strings.xml       ← App 名「小智收音机」
├── build.gradle / settings.gradle   ← AGP 8.5，minSdk 24（一加 7 Pro 骁龙 855 arm64）
└── .gitignore                      ← build 产物不入库
```

## 构建（开发机无 Android SDK 时，用本机用户级 SDK 或 CI 机器）
```bash
cd apk
gradle wrapper --gradle-version 8.7   # 首次生成 wrapper（或系统 gradle）
./gradlew assembleDebug               # 产物 apk/app/build/outputs/apk/debug/
```

## 说明
- App 加载的是**板子托管的页面**（`http://<ip>/`），网页里的 `/scan`、`/radio/list` 等
  接口全部由板子 httpd 提供——App 零接口逻辑，纯壳 + 自动发现
- 本地 assets 是兜底副本（板子离线页/换设备时用），正式链路走板子托管
- 发现协议端口 33369（`BoardDiscovery.kt` 顶部可改）；多板子按应答顺序返回

> AI生成
