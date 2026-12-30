package com.xiaozhi.radio

import android.content.Context
import android.net.wifi.WifiManager
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetAddress

/**
 * 局域网板子发现（UDP 广播）
 *
 * 向局域网广播发现包，收集板子应答；找到即返回。
 * 协议帧与固件端一致（0x02 探测帧 / 0x03 应答帧，见 main/protocols/udp_probe.h）；
 * 板子应答里的 IP 从 UDP 源地址取（更可靠），名字从负载里解析。
 *
 * 说明：默认发现端口按小智约定（可按需改 DISCOVERY_PORT）。
 * 发现不到时 App 降级为手动输入 IP，不阻塞使用。
 */
object BoardDiscovery {

    private const val DISCOVERY_PORT = 33369
    private const val DISCOVERY_MAGIC = 0x02
    private const val TIMEOUT_MS = 6000L
    private const val BUFFER_SIZE = 2048

    data class Board(val ip: String, val name: String)

    /**
     * 广播发现包并收集应答（阻塞，需子线程调用）
     * @return 发现的板子列表（按收到顺序）
     */
    fun discover(context: Context, timeoutMs: Long = TIMEOUT_MS): List<Board> {
        val boards = mutableListOf<Board>()
        var socket: DatagramSocket? = null
        try {
            // Android 12+ 需要 WiFi 锁持有者才能收组播/广播
            val wm = context.getSystemService(Context.WIFI_SERVICE) as? WifiManager
            val lock = wm?.createMulticastLock("xz_discovery")
            lock?.acquire()
        } catch (_: Exception) {}
        try {
            socket = DatagramSocket()
            socket.soTimeout = timeoutMs.toInt()
            val broadcast = InetAddress.getByName("255.255.255.255")
            socket.broadcast = true

            // 发现帧：02 | 00 00 | 10 | 16 | ssid(4, 空) | ... | seq(4)
            val frame = ByteArray(16)
            frame[0] = DISCOVERY_MAGIC.toByte()
            frame[3] = 16
            // seq 随意（板子按 0x03 应答）

            val packet = DatagramPacket(frame, frame.size, broadcast, DISCOVERY_PORT)
            socket.send(packet)

            val buf = ByteArray(BUFFER_SIZE)
            val reply = DatagramPacket(buf, buf.size)
            socket.receive(reply)   // 首个应答即最靠近的板子
            val srcIp = reply.address.hostAddress
            val name = parseName(buf, reply.length)
            boards.add(Board(srcIp, name))

            // 短窗口内继续收（多板子场景）
            val deadline = System.currentTimeMillis() + 800
            while (System.currentTimeMillis() < deadline) {
                try {
                    socket.soTimeout = 800
                    socket.receive(reply)
                    val ip2 = reply.address.hostAddress
                    if (boards.none { it.ip == ip2 }) {
                        boards.add(Board(ip2, parseName(buf, reply.length)))
                    }
                } catch (_: Exception) {
                    break
                }
            }
        } catch (_: Exception) {
            // 发现失败（不在同一网段/被拦）→ 返回空，App 降级手动输入
        } finally {
            socket?.close()
        }
        return boards
    }

    /** 从应答帧解析台名（帧头后跟名字，null 结尾） */
    private fun parseName(buf: ByteArray, len: Int): String {
        val limit = minOf(len, buf.size, 64).coerceAtLeast(4)
        var end = -1
        for (i in 4 until limit) {
            if (buf[i] == 0.toByte()) { end = i; break }
        }
        val raw = if (end > 4) buf.copyOfRange(4, end) else buf.copyOfRange(4, limit)
        return runCatching { String(raw, Charsets.UTF_8).trim('\u0000') }
            .getOrDefault("小智板子")
    }
}
