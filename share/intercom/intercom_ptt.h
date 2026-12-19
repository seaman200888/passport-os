#pragma once

// 对讲机 PTT 半双工状态机（纯逻辑，无 LVGL / FreeRTOS / socket 依赖，可主机单测）。
//
// 状态：
//   Idle       空闲（无人讲话，或未按住上键）
//   Requesting 已按住上键，等待服务器 PTT_GRANTED / PTT_BUSY
//   Talking    已获授权，正在录音发流
//   Busy       他人正在讲话（记录其短 ID）
//
// 收敛的线上竞争（2026-12-16 双机联调复盘）：
//   1. 松手早于 PTT_GRANTED 到达：不开始录音，立即回 PTT_OFF 释放信道；
//   2. 他人上一轮迟到的 TALK_END：按讲话者短 ID 过滤，不打断自己新一轮的讲话；
//      （同批次设备 MAC 前 2 字节相同，如 98c377f8 / 98c377f4，短 ID 用 8 位 hex 区分，
//        同时兼容旧服务端 4 位短 ID 的前缀匹配）
//   3. 松手事件被 LVGL 锁 / 应用切换门吞掉：tick() 物理按键对账，自动松 PTT；
//   4. PTT_ON / PTT_GRANTED 丢包：tick() 有界重发 PTT_ON（服务端对同一 talker 幂等）；
//   5. 自己讲话中收到他人 TALK_START（如 relay 重启丢状态）：立即停录转 Busy；
//   6. 按住上键等他人讲完：TALK_END / MEMBERS 确认信道空闲后自动发起请求。

#include <cstdint>
#include <cstring>

namespace intercom {

class IntercomPtt {
public:
    enum class State : uint8_t { Idle = 0, Requesting = 1, Talking = 2, Busy = 3 };
    enum Action : uint8_t {
        None           = 0,
        SendPttOn      = 1 << 0,
        SendPttOff     = 1 << 1,
        StartRecording = 1 << 2,
        StopRecording  = 1 << 3,
        ResetPlayback  = 1 << 4,
        DrainPlayback  = 1 << 5,
    };

    static constexpr uint32_t kRequestTimeoutMs = 600;
    static constexpr uint8_t kMaxRequestRetries = 2;
    static constexpr size_t kTalkerIdMaxLen = 8;

    State state() const { return state_; }
    bool btn_held() const { return btn_held_; }
    const char *talker() const { return talker_; }

    void reset() {
        state_ = State::Idle;
        btn_held_ = false;
        talker_[0] = '\0';
        req_started_ms_ = 0;
        req_retries_ = 0;
    }

    // 长按上键触发（达到长按阈值）。
    uint8_t press(uint32_t now_ms) {
        btn_held_ = true;
        if (state_ == State::Idle) {
            state_ = State::Requesting;
            req_started_ms_ = now_ms;
            req_retries_ = 0;
            return SendPttOn;
        }
        return None;
    }

    // 松手上键（LONG_UP / RELEASE / 物理对账兜底共用，幂等）。
    uint8_t release() {
        btn_held_ = false;
        if (state_ == State::Requesting || state_ == State::Talking) {
            const bool was_talking = (state_ == State::Talking);
            state_ = State::Idle;
            talker_[0] = '\0';
            return static_cast<uint8_t>(SendPttOff | (was_talking ? StopRecording : 0));
        }
        return None;
    }

    // 本地 StartRecording 失败：立刻回到 Idle 并释放服务端信道，避免空占 1.8s。
    uint8_t abort_local() {
        if (state_ == State::Talking || state_ == State::Requesting) {
            state_ = State::Idle;
            talker_[0] = '\0';
            return SendPttOff;
        }
        return None;
    }

    // 收到 PTT_GRANTED。
    uint8_t on_granted() {
        if (state_ == State::Talking) return None;  // 重发 PTT_ON 的重复授权，勿重启录音
        if (state_ == State::Requesting && btn_held_) {
            state_ = State::Talking;
            return StartRecording;
        }
        // 已松手或已被判忙：迟到授权不能开麦，立刻把信道还回去。
        return SendPttOff;
    }

    // 收到 PTT_BUSY（payload = 当前讲话者短 ID）。
    uint8_t on_busy(const char *talker) {
        if (state_ == State::Talking) return None;
        set_talker(talker);
        state_ = State::Busy;
        return None;
    }

    // 收到 TALK_START（payload = 讲话者短 ID）。
    uint8_t on_talk_start(const char *talker) {
        const bool changed = state_ != State::Busy || !same_talker(talker_, talker);
        set_talker(talker);
        if (state_ == State::Talking) {
            // 服务器已不再认我们为 talker（例如 relay 重启），必须停录对齐。
            state_ = State::Busy;
            return static_cast<uint8_t>(StopRecording | ResetPlayback);
        }
        state_ = State::Busy;
        return changed ? static_cast<uint8_t>(ResetPlayback) : static_cast<uint8_t>(None);
    }

    // 收到 TALK_END。self_id 为本机短 ID；talker 为 payload（旧服务端可能为空）。
    // 返回 None 表示这是过期/无关包，调用方不得停录音、停播放或改 UI。
    uint8_t on_talk_end(const char *talker, const char *self_id, uint32_t now_ms) {
        const bool has_id = talker && talker[0] != '\0';
        const bool is_self = has_id && same_talker(talker, self_id);

        if (state_ == State::Talking) {
            if (has_id && !is_self) return None;  // 别人上一轮迟到的结束包，忽略！
            state_ = State::Idle;
            talker_[0] = '\0';
            return static_cast<uint8_t>(StopRecording | DrainPlayback);
        }
        if (state_ == State::Requesting) {
            if (is_self) {
                // 自己上一轮「按下即松」的结束广播迟到，而本轮仍按住等待授权：
                // 不能退出 Requesting，否则本轮授权到达后会被当成迟到授权退回。
                return None;
            }
            if (has_id) return DrainPlayback;  // 前一位讲话者结束，我们的授权仍在路上
            // 旧服务端无 ID 兜底：刚发出请求 150ms 内收到的结束包视为前一轮残留。
            if (static_cast<uint32_t>(now_ms - req_started_ms_) < 150) return None;
            state_ = State::Idle;
            return DrainPlayback;
        }
        if (state_ == State::Busy) {
            if (has_id && !same_talker(talker, talker_)) return None;
            talker_[0] = '\0';
            if (btn_held_) {
                state_ = State::Requesting;
                req_started_ms_ = now_ms;
                req_retries_ = 0;
                return static_cast<uint8_t>(SendPttOn | DrainPlayback);
            }
            state_ = State::Idle;
            return DrainPlayback;
        }
        return DrainPlayback;
    }

    // 周期对账（30ms tick）。up_held 为消抖后的物理上键状态。
    uint8_t tick(uint32_t now_ms, bool up_held) {
        if ((state_ == State::Requesting || state_ == State::Talking) && !up_held) {
            return release();
        }
        if (state_ == State::Requesting &&
            static_cast<uint32_t>(now_ms - req_started_ms_) >= kRequestTimeoutMs) {
            if (req_retries_ < kMaxRequestRetries) {
                ++req_retries_;
                req_started_ms_ = now_ms;
                return SendPttOn;
            }
            state_ = State::Idle;
            return None;
        }
        return None;
    }

    // 成员列表对账（MEMBERS payload "count,talkerShortId"）。
    // 补出进房时已在讲话的人；Busy 时若服务端已无 talker，按按键状态收敛。
    uint8_t on_members_talker(const char *talker, uint32_t now_ms) {
        const bool has_talker = talker && talker[0] != '\0';
        if (state_ == State::Idle && has_talker) {
            set_talker(talker);
            state_ = State::Busy;
            return ResetPlayback;
        }
        if (state_ == State::Busy && has_talker && !same_talker(talker, talker_)) {
            set_talker(talker);
            return ResetPlayback;
        }
        if (state_ == State::Busy && !has_talker) {
            talker_[0] = '\0';
            if (btn_held_) {
                state_ = State::Requesting;
                req_started_ms_ = now_ms;
                req_retries_ = 0;
                return SendPttOn;
            }
            state_ = State::Idle;
        }
        return None;
    }

    // 短 ID 匹配：前 4 位必须一致；双方都满 8 位时必须 8 位全等。
    // 兼容旧服务端 4 位短 ID（"98C3" 可匹配 "98C377F8"），同时区分同批次设备
    // （"98C377F8" 与 "98C377F4" 不匹配）。
    static bool same_talker(const char *a, const char *b) {
        if (!a || !b || a[0] == '\0' || b[0] == '\0') return false;
        size_t i = 0;
        while (i < kTalkerIdMaxLen && a[i] != '\0' && b[i] != '\0') {
            if (a[i] != b[i]) return false;
            ++i;
        }
        return i >= 4;
    }

private:
    void set_talker(const char *talker) {
        if (!talker) {
            talker_[0] = '\0';
            return;
        }
        size_t n = 0;
        while (n < kTalkerIdMaxLen && talker[n] != '\0') {
            talker_[n] = talker[n];
            ++n;
        }
        talker_[n] = '\0';
    }

    State state_ = State::Idle;
    bool btn_held_ = false;
    char talker_[kTalkerIdMaxLen + 1] = {};
    uint32_t req_started_ms_ = 0;
    uint8_t req_retries_ = 0;
};

} // namespace intercom
