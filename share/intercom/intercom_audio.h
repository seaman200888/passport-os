#pragma once

// 对讲机独立音频服务（2026-12-13，方案 A：不碰小智冻结代码）。
//
// 移植自 xiaozhi::AudioService 的已验证线程模型，按对讲机简化：
//   * 固定 16kHz 单声道 16bit：录音编码 60ms/帧（960 samples），播放原生 16k 输出，
//     无采样率协商（relay 协议固定 16k Opus）。
//   * 编解码器状态都在 audio_workspace 的固定区（Owner::Intercom），
//     用 libopus caller-storage API（opus_encoder_init/opus_decoder_init），
//     不经过 esp_opus_enc 工厂 —— 与小智的 __wrap 内存分配互不干扰。
//   * 半双工：录音/播放共用一条常驻 worker（22KB 栈 = audio_workspace 实时区）。
//   * 生命周期接口带递归锁，可从任意任务调用；等待全部有上界。
//
// 线程模型（与小智一致）：
//   * 网络任务只调用 PushIncomingAudio() 写环形缓冲，绝不解码；
//   * 录音编码 / 播放解码只在 worker 任务里发生；
//   * Start*/Stop* 由调用方（控制/按键任务）发起，内部串行化。

#include <cstdint>
#include <cstddef>
#include <atomic>
#include "esp_err.h"
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>

namespace intercom {

// 编码：60ms @ 16kHz 单声道 16bit（1920 字节 PCM → ~250 字节 Opus）
constexpr size_t kEncPcmFrameBytes = 1920;
constexpr int kEncFrameDurationMs = 60;
constexpr int kSampleRate = 16000;
constexpr size_t kOpusFrameMaxBytes = 512;
// 解码：16kHz/60ms 单声道 PCM = 960 samples = 1920 字节（原生输出，无升采样）
constexpr size_t kMaxPcmFrameBytes = 1920;

class IntercomAudio {
public:
    static IntercomAudio &GetInstance();
    static void RequestStop();

    esp_err_t Init();
    bool Deinit();

    // ---- 网络任务调用：有界背压 ----
    void PushIncomingAudio(const uint8_t *opus_data, size_t len);

    // ---- 录音（PTT 按住说话）----
    bool StartRecording();
    void StopRecording();
    bool IsRecording() const { return is_recording_; }

    // ---- 取出已编码帧发送 ----
    bool PopEncodedFrame(uint8_t *out, size_t out_cap, size_t *out_len);
    bool HasPendingEncoded() const;
    void ResetEncodedQueue();

    // ---- 播放（收听别人讲话）----
    bool StartPlayback();
    void DrainPlayback();   // 非阻塞软停：播完缓冲剩余音频后 worker 自动回 Idle 并静音
    void StopPlayback();    // 阻塞式软停（等待排空，勿在 net_task 收包回调里调用）
    void AbortPlayback();   // 立刻丢弃缓冲并停止
    bool IsPlaying() const { return is_playing_; }
    bool HasPendingPlayback() const;

    // 深度待命省电：worker 空闲时关闭/恢复 ES8311 Codec 与 I2S 电源（保留 worker 与 UDP）。
    // StartRecording/StartPlayback 内部也会自动恢复供电，确保来呼叫即出声。
    bool SetCodecPowered(bool on);
    bool IsCodecPowered() const { return codec_powered_; }

    void Reset();

private:
    enum class Work : uint8_t { Idle, Record, Play };

    IntercomAudio();
    ~IntercomAudio();
    IntercomAudio(const IntercomAudio &) = delete;
    IntercomAudio &operator=(const IntercomAudio &) = delete;

    static void WorkerEntry(void *arg);
    void WorkerLoop();
    void RecordSection();
    void PlaySection();
    bool SetCodecPoweredLocked(bool on);

    bool WaitWorkIdle(uint32_t timeout_ms, const char *name);
    // 编解码状态分时复用 aux 固定区（与小智一致）：半双工，worker 空闲时才切换。
    bool InitCodecs();   // 只探测尺寸并校验容量，不做 init
    bool EnsureEncoder();
    bool EnsureDecoder();
    void ReleaseCodecs();

    struct Ring {
        uint8_t *buf;
        size_t cap;
        size_t head;
        size_t tail;
        size_t records;
        SemaphoreHandle_t lock;
        const char *name;
    };
    static void RingInit(Ring &r, uint8_t *buf, size_t cap, SemaphoreHandle_t lock,
                         const char *name);
    static size_t RingUsed(const Ring &r);
    static size_t RingFree(const Ring &r);
    static size_t RingCount(const Ring &r);
    static bool RingPush(Ring &r, const uint8_t *data, size_t len);
    static size_t RingPop(Ring &r, uint8_t *out, size_t out_cap);
    static void RingReset(Ring &r);
    static void RingRelease(Ring &r, uint8_t *&owned_buffer);

    // 编解码器状态：audio_workspace 固定区（caller-storage，无堆分配）
    void *opus_enc_state_{nullptr};
    void *opus_dec_state_{nullptr};

    std::atomic<bool> is_recording_{false};
    std::atomic<bool> is_playing_{false};
    std::atomic<bool> play_stop_{false};
    std::atomic<bool> play_drain_{false};
    // 播放轮次：worker 排空后静音期间若又有新音频 StartPlayback，靠它识别并继续播，
    // 避免「先把 work_ 置 Idle 再 I2C 静音」被新播放插入后把音量清 0 或丢唤醒。
    std::atomic<uint32_t> play_epoch_{0};

    uint8_t *opus_scratch_{nullptr};
    uint8_t *pcm_scratch_{nullptr};

    TaskHandle_t worker_task_{nullptr};
    StackType_t *worker_stack_{nullptr};
    StaticTask_t worker_tcb_{};
    // 🔴 2026-12-13：workspace 持有状态**独立记录**，不再靠 worker_stack_ 判断。
    //   栈改成堆上动态分配后 worker_stack_ 恒为 nullptr，旧判据会让 release 永不执行
    //   → owner 卡在 Intercom → 小智 acquire 失败重启。
    bool workspace_owned_{false};
    std::atomic<Work> work_{Work::Idle};
    std::atomic<bool> worker_quit_{false};
    SemaphoreHandle_t work_signal_{nullptr};
    SemaphoreHandle_t work_idle_{nullptr};
    SemaphoreHandle_t worker_stopped_{nullptr};

    SemaphoreHandle_t lifecycle_lock_{nullptr};
    StaticSemaphore_t sync_storage_[6]{};
    bool bsp_owned_{false};
    bool codec_powered_{false};

    static constexpr size_t kPlayRingCap = 6144;
    uint8_t *play_ring_buf_{nullptr};
    Ring play_ring_{};

    static constexpr size_t kTxRingCap = 4096;
    uint8_t *tx_ring_buf_{nullptr};
    Ring tx_ring_{};
};

} // namespace intercom
