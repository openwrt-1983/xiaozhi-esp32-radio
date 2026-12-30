#include "dns_server.h"
#include <cstring>
#include <esp_log.h>
#include <lwip/sockets.h>
#include <lwip/netdb.h>

#define TAG "DnsServer"

DnsServer::DnsServer() {
}

DnsServer::~DnsServer() {
    Stop();
}

void DnsServer::Start(esp_ip4_addr_t gateway) {
    // If already running, stop first
    if (running_) {
        Stop();
    }

    ESP_LOGI(TAG, "Starting DNS server");
    gateway_ = gateway;

    fd_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd_ < 0) {
        ESP_LOGE(TAG, "Failed to create socket");
        return;
    }

    struct sockaddr_in server_addr;
    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sin_family = AF_INET;
    server_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    server_addr.sin_port = htons(port_);

    if (bind(fd_, (struct sockaddr *)&server_addr, sizeof(server_addr)) < 0) {
        ESP_LOGE(TAG, "failed to bind port %d", port_);
        close(fd_);
        fd_ = -1;
        return;
    }

    running_ = true;
    xTaskCreate([](void* arg) {
        DnsServer* dns_server = static_cast<DnsServer*>(arg);
        dns_server->Run();
        vTaskDelete(NULL);
    }, "DnsServerTask", 4096, this, 5, &task_handle_);
}

void DnsServer::Stop() {
    if (!running_) {
        return;
    }

    ESP_LOGI(TAG, "Stopping DNS server");
    running_ = false;

    // Close socket to unblock recvfrom
    if (fd_ >= 0) {
        shutdown(fd_, SHUT_RDWR);
        close(fd_);
        fd_ = -1;
    }

    // Wait for task to finish
    if (task_handle_ != nullptr) {
        // Give the task some time to exit gracefully
        vTaskDelay(pdMS_TO_TICKS(100));
        task_handle_ = nullptr;
    }
}

// 【xg11】重写 DNS 应答：
// 旧实现把原始请求（含 AAAA/HTTPS 查询、EDNS0 OPT 附加段）后面硬拼一条 A 记录：
//   - 问 AAAA 却答 A（question type 与 answer type 不一致）→ 系统判为无效应答，DNS 超时重试；
//   - 原请求带 EDNS0（ARCOUNT>0）时把 A 记录插到 OPT 之后，报文布局非法；
//   - 每次查询都 ESP_LOGI，Windows/NCSI 探测频发时串口输出拖慢网络任务。
// 新实现：只保留原 header+第一条 question，重新计算各计数；A/IN 查询回一条 A=网关，
// 其余类型（AAAA/HTTPS 等）回 ANCOUNT=0 的合法 NODATA 应答，客户端立即改用 A 结果。
void DnsServer::Run() {
    uint8_t request[512];
    uint8_t response[512];
    while (running_) {
        struct sockaddr_in client_addr;
        socklen_t client_addr_len = sizeof(client_addr);
        int len = (int)recvfrom(fd_, (char*)request, sizeof(request), 0,
                                (struct sockaddr *)&client_addr, &client_addr_len);
        if (len < 0) {
            if (!running_) {
                // Socket was closed during Stop(), exit gracefully
                break;
            }
            ESP_LOGE(TAG, "recvfrom failed, errno=%d", errno);
            continue;
        }
        if (!running_) {
            break;
        }
        // DNS header 最小 12 字节
        if (len < 12) {
            continue;
        }
        // 只响应标准查询（QR=0, OPCODE=0, QDCOUNT=1）；忽略应答包/非标准请求
        const uint8_t flags_hi = request[2];
        const uint16_t qdcount = (uint16_t)((request[4] << 8) | request[5]);
        if ((flags_hi & 0x80) || (flags_hi & 0x78) || qdcount != 1) {
            continue;
        }

        // 解析 QNAME，定位 question 结束位置（QNAME + QTYPE(2) + QCLASS(2)）
        int pos = 12;
        bool name_ok = false;
        while (pos < len) {
            uint8_t label_len = request[pos];
            if (label_len == 0) {
                pos += 1;
                name_ok = true;
                break;
            }
            if (label_len & 0xC0) {  // 查询报文不应含压缩指针
                break;
            }
            if (pos + 1 + label_len > len) {
                break;
            }
            pos += 1 + label_len;
        }
        int qend = pos + 4;
        if (!name_ok || qend > len || qend + 16 > (int)sizeof(response)) {
            continue;
        }
        const uint16_t qtype = (uint16_t)((request[pos] << 8) | request[pos + 1]);
        const uint16_t qclass = (uint16_t)((request[pos + 2] << 8) | request[pos + 3]);

        // 组装应答：header + 原 question（去掉 authority/additional 如 EDNS0 OPT）
        memset(response, 0, 12);
        response[0] = request[0];  // ID
        response[1] = request[1];
        // FLAGS: QR=1, AA=1, 保留 RD, RA=1, RCODE=0
        response[2] = (uint8_t)(0x84 | (flags_hi & 0x01));
        response[3] = 0x80;
        response[5] = 1;  // QDCOUNT=1
        int out = 12;
        memcpy(response + out, request + 12, (size_t)(qend - 12));
        out = qend;

        // 仅 A(1) + IN(1) 给真实地址；AAAA/HTTPS 等回空答案（NODATA），避免客户端等超时
        if (qtype == 1 && qclass == 1) {
            response[7] = 1;  // ANCOUNT=1
            // 指向 question 中的 QNAME（偏移 12 = 0xC00C）
            response[out++] = 0xC0;
            response[out++] = 0x0C;
            // TYPE=A, CLASS=IN, TTL=60s, RDLENGTH=4
            response[out++] = 0x00; response[out++] = 0x01;
            response[out++] = 0x00; response[out++] = 0x01;
            response[out++] = 0x00; response[out++] = 0x00;
            response[out++] = 0x00; response[out++] = 0x3C;
            response[out++] = 0x00; response[out++] = 0x04;
            memcpy(response + out, &gateway_.addr, 4);  // 192.168.4.1（网络字节序）
            out += 4;
        }

        if (out > 12 && out <= (int)sizeof(response)) {
            sendto(fd_, response, out, 0, (struct sockaddr *)&client_addr, client_addr_len);
        }
    }

    task_handle_ = nullptr;
    ESP_LOGI(TAG, "DNS server task exiting");
}
