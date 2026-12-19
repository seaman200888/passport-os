#include "intercom_proto.h"
#include "intercom_names.h"

#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "lwip/inet.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <atomic>
#include <cerrno>
#include <cstring>
#include <mutex>

namespace intercom {

static const char *TAG = "intercom-net";

uint8_t g_device_id[6] = {0};

static int s_sock = -1;
static struct sockaddr_in s_server{};
static bool s_server_valid = false;
static std::atomic<uint32_t> s_seq{1};
static std::atomic<int64_t> s_last_rx_us{0};
static std::atomic<bool> s_running{false};
static EventHandler s_handler = nullptr;
static std::mutex s_send_mutex;
static std::mutex s_name_mutex;
static char s_self_name[kNicknameBufSize] = {};
static int64_t s_last_down_notify_us = 0;

// --- 小端读写（relay.js 全部 writeUInt16LE/writeUInt32LE） ---
static uint16_t rd16(const uint8_t *p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}
static uint32_t rd32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
static void wr16(uint8_t *p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
}
static void wr32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
    p[2] = static_cast<uint8_t>(v >> 16);
    p[3] = static_cast<uint8_t>(v >> 24);
}

void SetEventHandler(EventHandler fn) { s_handler = fn; }

bool NetInit() {
    if (s_running.load()) {
        ESP_LOGW(TAG, "net task still running, refuse re-init");
        return false;
    }
    // 设备身份：STA MAC 后 6 字节（与 relay.js 端一致）
    uint8_t mac[6]{};
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) != ESP_OK) {
        ESP_LOGE(TAG, "esp_read_mac failed");
        return false;
    }
    std::memcpy(g_device_id, mac, 6);

    // 若上次任务的 socket 还没收尾（旧任务 50ms 轮询内），先代为关闭，避免泄漏
    if (s_sock >= 0) {
        lwip_close(s_sock);
        s_sock = -1;
    }

    int fd = lwip_socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (fd < 0) {
        ESP_LOGE(TAG, "lwip_socket failed errno=%d", errno);
        return false;
    }
    int opt = 1;
    lwip_setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    int flags = lwip_fcntl(fd, F_GETFL, 0);
    if (flags >= 0) lwip_fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    // 让 lwIP 分配本地端口（对讲机不做服务端，无需固定端口）
    struct sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_port = htons(0);
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    lwip_bind(fd, reinterpret_cast<struct sockaddr *>(&local), sizeof(local));

    // DNS 解析（阻塞，仅 app 启动时一次）
    struct addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    struct addrinfo *res = nullptr;
    if (getaddrinfo(kServerHost, nullptr, &hints, &res) != 0 || !res) {
        ESP_LOGE(TAG, "dns resolve %s failed", kServerHost);
        lwip_close(fd);
        // type=0 连接层事件；此处运行在 app 任务上下文（UI 锁可选）
        if (s_handler) s_handler(0, 0, reinterpret_cast<const uint8_t *>("dns-fail"), 8);
        return false;
    }
    const auto *ai = reinterpret_cast<const struct sockaddr_in *>(res->ai_addr);
    s_server = *ai;
    s_server.sin_port = htons(kServerPort);
    freeaddrinfo(res);

    s_sock = fd;
    s_server_valid = true;
    s_last_rx_us.store(esp_timer_get_time());
    ESP_LOGI(TAG, "net init ok server=%s:%u devid=%02x%02x%02x%02x%02x%02x",
             inet_ntoa(s_server.sin_addr), kServerPort,
             g_device_id[0], g_device_id[1], g_device_id[2],
             g_device_id[3], g_device_id[4], g_device_id[5]);
    return true;
}

void NetDeinit() { s_running.store(false); }

bool NetRunning() { return s_running.load(); }

bool Send(uint8_t type, uint32_t room_id, const uint8_t *payload, size_t len) {
    if (len > kMaxPayload) return false;
    std::lock_guard<std::mutex> lock(s_send_mutex);
    if (s_sock < 0 || !s_server_valid) return false;

    uint8_t buf[kHeaderLen + kMaxPayload];
    buf[0] = 0x59;  // magic 0x5A59 小端
    buf[1] = 0x5A;
    buf[2] = type;
    buf[3] = 1;  // version
    wr32(buf + 4, room_id);
    wr32(buf + 8, s_seq.fetch_add(1));
    std::memcpy(buf + 12, g_device_id, 6);
    buf[18] = 0;  // reserved
    buf[19] = 0;
    wr16(buf + 20, static_cast<uint16_t>(len));
    if (len) std::memcpy(buf + kHeaderLen, payload, len);

    const ssize_t sent = lwip_sendto(s_sock, buf, kHeaderLen + len, 0,
                                     reinterpret_cast<const struct sockaddr *>(&s_server),
                                     sizeof(s_server));
    return sent == static_cast<ssize_t>(kHeaderLen + len);
}

void SetSelfName(const char *name) {
    std::lock_guard<std::mutex> lock(s_name_mutex);
    sanitize_nickname(s_self_name, sizeof(s_self_name), name);
}

const char *GetSelfName() {
    static char s_snapshot[kNicknameBufSize] = {};
    std::lock_guard<std::mutex> lock(s_name_mutex);
    std::memcpy(s_snapshot, s_self_name, sizeof(s_snapshot));
    return s_snapshot;
}

bool SendSelfName() {
    char name[kNicknameBufSize];
    {
        std::lock_guard<std::mutex> lock(s_name_mutex);
        std::memcpy(name, s_self_name, sizeof(name));
    }
    if (name[0] == '\0') return false;
    return Send(T_SET_NAME, 0, reinterpret_cast<const uint8_t *>(name), std::strlen(name));
}

int64_t LastRxAgeMs() {
    if (!s_running.load() || s_sock < 0) return INT64_MAX;
    return (esp_timer_get_time() - s_last_rx_us.load()) / 1000;
}

// 常驻网络任务：收包循环 + 10s 心跳 + 40s 掉线判定。由 app 的 start() 创建。
// 退出时只关闭「本任务创建时的 socket」：若 app 已重启并换了新 fd，旧任务不碰它。
void NetTask(void *arg) {
    s_running.store(true);
    const int fd = s_sock;  // 本任务负责的 socket 代际
    uint8_t buf[kHeaderLen + kMaxPayload + 64];
    int64_t last_hb_us = esp_timer_get_time();
    SendSelfName();          // 先报名字再心跳，服务器收到 PTT_ON 时即可广播真名
    Send(T_HEARTBEAT, 0);    // 启动即报备，服务器立刻认识设备

    while (s_running.load()) {
        // 收包（每次唤醒最多 8 包，防止心跳被饿死）
        for (int i = 0; i < 8; ++i) {
            if (fd < 0) break;
            ssize_t n = lwip_recvfrom(fd, buf, sizeof(buf), MSG_DONTWAIT, nullptr, nullptr);
            if (n < 0) break;  // EWOULDBLOCK / 无包
            if (n < static_cast<ssize_t>(kHeaderLen)) continue;
            if (buf[0] != 0x59 || buf[1] != 0x5A) continue;  // magic
            const uint8_t type = buf[2];
            const uint32_t room_id = rd32(buf + 4);
            const uint16_t plen = rd16(buf + 20);
            if (static_cast<size_t>(n) < kHeaderLen + plen) continue;
            s_last_rx_us.store(esp_timer_get_time());
            if (s_handler) s_handler(type, room_id, buf + kHeaderLen, plen);
        }

        const int64_t now = esp_timer_get_time();
        // 心跳
        if (now - last_hb_us >= static_cast<int64_t>(kHeartbeatMs) * 1000) {
            Send(T_HEARTBEAT, 0);
            last_hb_us = now;
        }
        // 掉线判定：40s 无任何服务器包 → 通知 app 一次，之后每 40s 重报
        if (now - s_last_rx_us.load() >= static_cast<int64_t>(kDownMs) * 1000) {
            if (now - s_last_down_notify_us >= static_cast<int64_t>(kDownMs) * 1000) {
                s_last_down_notify_us = now;
                if (s_handler) s_handler(0, 0, reinterpret_cast<const uint8_t *>("down"), 4);
            }
        } else {
            s_last_down_notify_us = 0;
        }

        vTaskDelay(pdMS_TO_TICKS(50));
    }

    // 收尾：只关本任务代际的 socket（新实例可能已换 fd）
    if (fd >= 0 && fd == s_sock) {
        lwip_close(fd);
        s_sock = -1;
    }
    if (s_sock < 0) s_server_valid = false;
    ESP_LOGI(TAG, "net task exit");
    vTaskDelete(nullptr);
}

} // namespace intercom
