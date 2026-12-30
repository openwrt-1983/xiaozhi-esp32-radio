#ifndef _BT_AUDIO_MANAGER_H_
#define _BT_AUDIO_MANAGER_H_

// 经典蓝牙（BR/EDR）A2DP 音频管理：支持两种角色，供配网页切换
//   mode 0 = 关闭（默认，不占用蓝牙内存）
//   mode 1 = 蓝牙发射（A2DP Source）：本机扫描/连接蓝牙耳机/音箱，把电台/小智的声音发过去
//   mode 2 = 蓝牙音箱（A2DP Sink）：手机/电脑搜索并连接本机，用板载 MAX98357A 放歌
//
// 注意：经典蓝牙常驻约 90KB 内部堆，本板（4MB Flash、无 PSRAM 的经典 ESP32）上
// 与 WiFi + 小智云端 + LVGL 无法共存（实测蓝牙模式启动后只剩约 40KB，LVGL 应用主题
// 时 malloc 失败进入 LV_ASSERT_NULL 死循环 → 看门狗）。因此 mode 1/2 启动时走
// 「纯蓝牙模式」：不初始化 Application（不连 WiFi、不跑小智云端），只跑蓝牙音频 +
// OLED 状态；长按 BOOT 键 3 秒写回 mode 0 并重启回小智 WiFi 模式。
void BtAudioStart();

// 读取 NVS 保存的蓝牙模式（bt/mode，非法值归一为 0）。
int BtAudioSavedMode();

// 纯蓝牙模式入口：初始化板级显示/音频 + 蓝牙，进入不返回的状态循环。
void BtAudioRunStandalone();

#endif // _BT_AUDIO_MANAGER_H_
