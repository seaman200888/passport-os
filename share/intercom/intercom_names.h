#pragma once

// 对讲机讲话者昵称：清洗、线协议编解码（纯逻辑，无 LVGL / FreeRTOS / socket 依赖，可主机单测）。
//
// 名字来源（2026-12-16 主人定）：首页电子工牌档案姓名（home_profile.name）。
// 线协议（向后兼容）：
//   设备 -> 服务器：0x0A SET_NAME，payload = UTF-8 昵称（1~27 字节，最多 9 个汉字）
//   服务器 -> 设备：TALK_START / PTT_BUSY payload = "SHORTID|昵称"（无昵称时退化为 "SHORTID"）
//                   MEMBERS payload = "count,SHORTID|昵称"
//   旧固件只取前 8 字节短 ID，遇到第 9 字节 '|' 自动截断，天然兼容。
//
// 显示兜底：对方未设工牌姓名或是旧固件时，UI 显示「对方正在讲话」，不再露出机器 hex 短 ID。

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace intercom {

constexpr size_t kNicknameMaxBytes = 27;  // 9 个 UTF-8 汉字（3B × 9）
constexpr size_t kNicknameBufSize = kNicknameMaxBytes + 1;

namespace detail {

inline bool is_nickname_delimiter(unsigned char c) {
    return c == '|' || c == ',' || c == ';' || c == '=' || c == ':';
}

} // namespace detail

// 清洗 UTF-8 昵称：
//   - 剥掉 4 字节补充平面字符（emoji 等，buddy_font_16 无字形）；
//   - 跳过非法 UTF-8 续字节、ASCII 控制字符与协议分隔符（| , ; = :）；
//   - 去掉首尾空白，中间连续空白折叠为一个空格；
//   - 按完整 UTF-8 码点截断到 cap-1 且不超过 kNicknameMaxBytes，绝不切断汉字。
// src_len 为字节长度；传 static_cast<size_t>(-1) 表示 NUL 结尾字符串。
inline void sanitize_nickname(char *dst, size_t cap, const char *src,
                              size_t src_len = static_cast<size_t>(-1)) {
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    if (!src) return;
    const size_t limit = (cap - 1 < kNicknameMaxBytes) ? (cap - 1) : kNicknameMaxBytes;
    const unsigned char *p = reinterpret_cast<const unsigned char *>(src);
    size_t out = 0;
    bool pending_space = false;

    for (size_t i = 0; i < src_len && p[i] != '\0';) {
        const unsigned char c = p[i];
        if (c < 0x80) {
            if (c == ' ' || c == '\t') {
                if (out > 0) pending_space = true;
                ++i;
                continue;
            }
            if (c < 0x20 || c == 0x7F || detail::is_nickname_delimiter(c)) {
                ++i;
                continue;
            }
            if (pending_space && out + 1 < limit) {
                dst[out++] = ' ';
            }
            pending_space = false;
            if (out >= limit) break;
            dst[out++] = static_cast<char>(c);
            ++i;
            continue;
        }

        size_t len = 0;
        if ((c & 0xE0) == 0xC0) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) {
            // 4 字节 emoji / 补充平面：剥掉
            i += (i + 4 <= src_len && (p[i + 1] & 0xC0) == 0x80 &&
                  (p[i + 2] & 0xC0) == 0x80 && (p[i + 3] & 0xC0) == 0x80)
                     ? 4
                     : 1;
            continue;
        } else {
            ++i;
            continue;
        }
        if (i + len > src_len) break;
        bool valid = true;
        for (size_t k = 1; k < len; ++k) {
            if ((p[i + k] & 0xC0) != 0x80) {
                valid = false;
                break;
            }
        }
        if (!valid) {
            ++i;
            continue;
        }
        if (pending_space && out > 0 && out + 1 <= limit) {
            if (out + 1 + len > limit) break;
            dst[out++] = ' ';
        }
        pending_space = false;
        if (out + len > limit) break;
        for (size_t k = 0; k < len; ++k) dst[out++] = static_cast<char>(p[i + k]);
        i += len;
    }
    dst[out] = '\0';
}

// 编码服务器广播的讲者字段："SHORTID|昵称"（昵称为空则仅 "SHORTID"）。返回字节数（不含 NUL）。
inline size_t encode_talker_payload(char *dst, size_t cap, const char *short_id,
                                    const char *name) {
    if (!dst || cap == 0) return 0;
    dst[0] = '\0';
    if (!short_id) return 0;
    size_t id_len = 0;
    while (id_len < 8 && short_id[id_len] != '\0') ++id_len;
    if (id_len == 0 || id_len + 1 > cap) return 0;
    std::memcpy(dst, short_id, id_len);
    size_t out = id_len;

    char clean[kNicknameBufSize];
    sanitize_nickname(clean, sizeof(clean), name);
    if (clean[0] != '\0' && out + 1 < cap) {
        const size_t name_len = std::strlen(clean);
        if (out + 1 + name_len < cap) {
            dst[out++] = '|';
            std::memcpy(dst + out, clean, name_len);
            out += name_len;
        }
    }
    dst[out] = '\0';
    return out;
}

// 解析服务器广播的讲者字段："SHORTID[|昵称]"。
// id_out 始终输出最多 8 字节短 ID；无昵称或昵称非法时 name_out 为空串。
inline void parse_talker_payload(const uint8_t *payload, size_t len, char id_out[9],
                                 char name_out[kNicknameBufSize]) {
    if (id_out) {
        size_t n = 0;
        if (payload) {
            while (n < 8 && n < len && payload[n] != '|' && payload[n] != '\0') {
                id_out[n] = static_cast<char>(payload[n]);
                ++n;
            }
        }
        id_out[n] = '\0';
    }
    if (name_out) {
        name_out[0] = '\0';
        if (payload && len > 9 && payload[8] == '|') {
            sanitize_nickname(name_out, kNicknameBufSize,
                              reinterpret_cast<const char *>(payload + 9), len - 9);
        }
    }
}

} // namespace intercom
