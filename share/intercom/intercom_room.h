#pragma once

// 对讲机房间协议纯解析与音量钳制（R445 / R446，2026-12-17）。
// 零 LVGL / FreeRTOS / socket 依赖，可独立编译单测。
//
// 线协议（全部向后兼容旧固件）：
//   CREATE_OK / JOIN_OK : "房号" 或 "房号:is_owner:has_pwd"（如 "123456:1:0"）
//   MY_ROOMS_LIST       : "房号:人数:has_pwd,..."（兼容旧格式 "房号:人数,..."）
//   QUERY_MEMBERS (0x0C): payload = 十进制起始偏移（空 = 0）
//   MEMBER_LIST  (0x8E) : "total,offset,is_owner,SHORTID[|昵称],..."（每页 ≤8 人）

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "intercom_names.h"

namespace intercom {

constexpr size_t kMemberPageSize = 8;

struct RoomEntry {
    char id[8];
    int members;
    bool has_pwd;
};

struct MemberEntry {
    char id[9];
    char name[kNicknameBufSize];
};

inline int parse_dec(const uint8_t *p, size_t len, size_t &i) {
    int v = 0;
    int digits = 0;
    while (i < len && digits < 7 && p[i] >= '0' && p[i] <= '9') {
        v = v * 10 + static_cast<int>(p[i] - '0');
        ++i;
        ++digits;
    }
    return v;
}

// 解析 CREATE_OK / JOIN_OK。旧服务端只发 6 位房号时 is_owner/has_pwd 均为 false。
inline bool parse_join_ok(const uint8_t *payload, size_t len, char room_out[8],
                          bool *is_owner, bool *has_pwd) {
    if (!payload || len < 6 || !room_out) return false;
    for (size_t k = 0; k < 6; ++k) {
        if (payload[k] < '0' || payload[k] > '9') return false;
        room_out[k] = static_cast<char>(payload[k]);
    }
    room_out[6] = '\0';
    if (is_owner) *is_owner = false;
    if (has_pwd) *has_pwd = false;

    size_t i = 6;
    if (i < len && payload[i] == ':') {
        ++i;
        if (i < len && (payload[i] == '0' || payload[i] == '1')) {
            if (is_owner) *is_owner = (payload[i] == '1');
            ++i;
            if (i < len && payload[i] == ':') {
                ++i;
                if (i < len && (payload[i] == '0' || payload[i] == '1')) {
                    if (has_pwd) *has_pwd = (payload[i] == '1');
                }
            }
        }
    }
    return true;
}

// 解析 MY_ROOMS_LIST（兼容 "id:members" 与 "id:members:has_pwd"）。
inline size_t parse_room_list(const char *text, RoomEntry *out, size_t cap) {
    if (!text || !out || cap == 0) return 0;
    size_t count = 0;
    const uint8_t *p = reinterpret_cast<const uint8_t *>(text);
    const size_t len = std::strlen(text);
    size_t i = 0;
    while (i < len && count < cap) {
        RoomEntry entry{};
        int digits = 0;
        while (i < len && digits < 6 && p[i] >= '0' && p[i] <= '9') {
            entry.id[digits++] = static_cast<char>(p[i++]);
        }
        entry.id[digits] = '\0';
        if (digits == 6 && i < len && p[i] == ':') {
            ++i;
            entry.members = parse_dec(p, len, i);
            if (i < len && p[i] == ':') {
                ++i;
                if (i < len && (p[i] == '0' || p[i] == '1')) {
                    entry.has_pwd = (p[i] == '1');
                    ++i;
                }
            }
            out[count++] = entry;
        }
        while (i < len && p[i] != ',') ++i;
        if (i < len && p[i] == ',') ++i;
    }
    return count;
}

// 解析 MEMBER_LIST："total,offset,is_owner,SHORTID[|昵称],..."
inline bool parse_member_list(const uint8_t *payload, size_t len, int *total, int *offset,
                              bool *is_owner, MemberEntry *items, size_t cap,
                              size_t *count_out) {
    if (!payload || !total || !offset || !is_owner || !items || !count_out) return false;
    *count_out = 0;
    size_t i = 0;
    if (i >= len || payload[i] < '0' || payload[i] > '9') return false;
    *total = parse_dec(payload, len, i);
    if (i >= len || payload[i] != ',') return false;
    ++i;
    *offset = parse_dec(payload, len, i);
    if (i >= len || payload[i] != ',') return false;
    ++i;
    *is_owner = false;
    if (i < len && (payload[i] == '0' || payload[i] == '1')) {
        *is_owner = (payload[i] == '1');
        ++i;
    }
    if (i < len && payload[i] == ',') ++i;

    while (i < len && *count_out < cap) {
        const size_t start = i;
        while (i < len && payload[i] != ',') ++i;
        const size_t item_len = i - start;
        if (item_len >= 8) {
            MemberEntry entry{};
            parse_talker_payload(payload + start, item_len, entry.id, entry.name);
            items[(*count_out)++] = entry;
        }
        if (i < len && payload[i] == ',') ++i;
    }
    return true;
}

inline uint8_t clamp_volume(int v) {
    if (v < 0) return 0;
    if (v > 100) return 100;
    return static_cast<uint8_t>(v);
}

// ---- 输码编辑器（房号与房间密码均固定 6 位数字，0..9 循环回绕）----
// 统一固定 6 位：避免可变长度下客人输 4 位提前提交、永远进不了 6 位密码房的问题；
// 末位为 0 的 6 位密码（如 123000）也始终按 6 位完整提交。
struct PasswordEditor {
    static constexpr int kLength = 6;
    uint8_t digits[kLength] = {0, 0, 0, 0, 0, 0};
    int len = kLength;

    void reset() {
        len = kLength;
        for (int i = 0; i < kLength; ++i) digits[i] = 0;
    }

    // 上键：当前格 0..9 循环 +1（9 → 0）。
    void increment(int slot) {
        if (slot < 0 || slot >= kLength) return;
        digits[slot] = static_cast<uint8_t>((digits[slot] + 1) % 10);
    }

    // 下键：当前格 0..9 循环 -1（0 → 9），不改变位数。
    void decrement(int slot) {
        if (slot < 0 || slot >= kLength) return;
        digits[slot] = static_cast<uint8_t>((digits[slot] + 9) % 10);
    }

    size_t format(char out[8]) const {
        if (!out) return 0;
        for (int i = 0; i < kLength; ++i) {
            out[i] = static_cast<char>('0' + (digits[i] < 10 ? digits[i] : 0));
        }
        out[kLength] = '\0';
        return static_cast<size_t>(kLength);
    }
};

} // namespace intercom
