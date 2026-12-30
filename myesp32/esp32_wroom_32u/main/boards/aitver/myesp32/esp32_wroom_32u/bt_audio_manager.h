#ifndef _BT_AUDIO_MANAGER_H_
#define _BT_AUDIO_MANAGER_H_

// 经典蓝牙（BR/EDR）A2DP 音频管理：支持两种角色，供配网页切换
//   mode 0 = 关闭（默认，不占用蓝牙内存）
//   mode 1 = 蓝牙发射（A2DP Source）：本机扫描/连接蓝牙耳机/音箱，把电台/小智的声音发过去
//   mode 2 = 蓝牙音箱（A2DP Sink）：手机/电脑搜索并连接本机，用板载 MAX98357A 放歌
void BtAudioStart();

#endif // _BT_AUDIO_MANAGER_H_
