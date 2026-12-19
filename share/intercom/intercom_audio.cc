#include "apps/intercom/intercom_audio.h"
#include "apps/xiaozhi/opus_decoder_storage.h"
#include "bsp_audio.h"
#include "audio_workspace.h"
#include "speaker_dsp.h"
#include <esp_log.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <cstring>
#include <cstdlib>

static const char *TAG = "intercom_audio";

// libopus 公开 API（esp_audio_codec 自带的 libopus，opus_decoder_storage.h 已
// 声明解码侧与 encoder_get_size/init；这里补编码与参数控制）。
// 请求码来自 opus_defines.h，固定值，见注释。
extern "C" {
struct OpusEncoder;
int opus_encode(OpusEncoder *st, const int16_t *pcm, int frame_size,
                unsigned char *data, int32_t max_data_bytes);
int opus_encoder_ctl(OpusEncoder *st, int request, ...);
}
constexpr int OPUS_APPLICATION_VOIP = 2048;   // opus_defines.h OPUS_APPLICATION_VOIP
constexpr int OPUS_SET_BITRATE_REQUEST = 4002;
constexpr int OPUS_SET_COMPLEXITY_REQUEST = 4010;
constexpr int OPUS_SET_DTX_REQUEST = 4016;
constexpr int OPUS_AUTO = -1000;

namespace intercom {
namespace {

std::atomic<bool> s_cancel_requested{false};

constexpr int kChannels = 1;
constexpr int kBitsPerSample = 16;

// 有界等待上界（与小智一致，卡住也必须能收尾）
constexpr uint32_t kWorkIdleTimeoutMs = 1500;
constexpr uint32_t kPlaybackDrainTimeoutMs = 2000;
constexpr uint32_t kPlaybackAbortTimeoutMs = 800;
constexpr uint32_t kPlaybackEnqueueWaitMs = 1000;

// 对讲机讲究低延迟：攒 1 帧（60ms）就开播，不做 TTS 式预缓冲。
constexpr size_t kPlaybackPrebufferFrames = 1;

// 播放音量跟随整机音量（与小智一致，无隐藏上限）。
constexpr uint8_t kPlaybackVolume = 100;

constexpr size_t kRingHdr = 2;

// 常驻 worker 栈：Opus 编解码临时缓冲在栈上。
//
// 🔴🔴 2026-12-13 四次试错的完整结论（全写过一遍，别再走回头路）：
//   ① 22KB 借共享区（audio_workspace::storage）→ **爆栈**
//      （Stack protection fault / silk_pitch_analysis_core）
//   ② 扩共享区 kRealtimeBytes 到 30KB → **小智重启**
//      （静态数组 +8KB = 永久少 8KB 堆，heap_init 60→52 KiB）
//   ③ 对讲机另开 28KB 静态数组 → **更惨**（22+28+26=76KB 静态，free heap 只剩 15KB）
//   ④ 28KB **堆上动态**分配 → 功能对了，但**偶发「音频未就绪」**：
//      实测要 28KB **连续**块，而碎片化后 largest 只剩 26624 B（差 2048）→ xTaskCreate 失败
//
//   ✅ 最终：**25KB + 指定内部 RAM 申请**（本次 v1.19）
//      · 实测峰值用量 23940 B（28KB 时剩 4732），25KB 留 **1660 B** 余量
//        （比小智的 800 B 还宽裕）
//      · 25600 B < 26624 B（碎片时的最大块）→ 现在这种碎片程度也能分配成功
//      · 同时用 heap_caps_malloc 指定 MALLOC_CAP_INTERNAL，减少碎片干扰
constexpr size_t kWorkerStack = 25 * 1024;

// aux 固定区布局：encoder / decoder 分时复用同一块区域（与小智一致 —— 半双工，
// 两个状态不同时存在，切换只发生在 worker 空闲时，由 StartRecording/StartPlayback
// 保证）。单声道 opus 状态实测 ≤ 26KB 容量（esp_opus_enc 裁剪配置）。
size_t s_enc_bytes = 0;
size_t s_dec_bytes = 0;

} // namespace

// ------------------------------------------------------------------ ring buffer

void IntercomAudio::RingInit(Ring &r, uint8_t *buf, size_t cap, SemaphoreHandle_t lock,
                             const char *name) {
    r.buf = buf;
    r.cap = cap;
    r.head = 0;
    r.tail = 0;
    r.records = 0;
    r.lock = lock;
    r.name = name;
}

size_t IntercomAudio::RingUsed(const Ring &r) {
    return (r.head + r.cap - r.tail) % r.cap;
}

size_t IntercomAudio::RingFree(const Ring &r) {
    return r.cap - RingUsed(r) - 1;
}

size_t IntercomAudio::RingCount(const Ring &r) {
    if (r.lock == nullptr) return 0;
    size_t count = 0;
    if (xSemaphoreTake(r.lock, pdMS_TO_TICKS(20)) == pdTRUE) {
        count = r.records;
        xSemaphoreGive(r.lock);
    }
    return count;
}

bool IntercomAudio::RingPush(Ring &r, const uint8_t *data, size_t len) {
    if (r.lock == nullptr || len == 0 || len > 0xFFFF) return false;

    bool ok = false;
    if (xSemaphoreTake(r.lock, pdMS_TO_TICKS(20)) == pdTRUE) {
        const size_t need = kRingHdr + len;
        if (r.buf != nullptr && RingFree(r) >= need) {
            if (r.head + need <= r.cap) {
                r.buf[r.head] = (uint8_t)(len & 0xFF);
                r.buf[r.head + 1] = (uint8_t)((len >> 8) & 0xFF);
                std::memcpy(r.buf + r.head + kRingHdr, data, len);
            } else {
                for (size_t i = 0; i < need; ++i) {
                    uint8_t byte;
                    if (i == 0) byte = (uint8_t)(len & 0xFF);
                    else if (i == 1) byte = (uint8_t)((len >> 8) & 0xFF);
                    else byte = data[i - kRingHdr];
                    r.buf[(r.head + i) % r.cap] = byte;
                }
            }
            r.head = (r.head + need) % r.cap;
            r.records++;
            ok = true;
        }
        xSemaphoreGive(r.lock);
    }
    return ok;
}

size_t IntercomAudio::RingPop(Ring &r, uint8_t *out, size_t out_cap) {
    if (r.lock == nullptr) return 0;
    size_t result = 0;
    if (xSemaphoreTake(r.lock, pdMS_TO_TICKS(20)) != pdTRUE) return 0;

    if (r.buf != nullptr && RingUsed(r) >= kRingHdr) {
        const size_t h = r.tail;
        const size_t len = (size_t)r.buf[h] | ((size_t)r.buf[(h + 1) % r.cap] << 8);
        if (len > 0 && len <= out_cap && RingUsed(r) >= kRingHdr + len) {
            for (size_t i = 0; i < len; ++i) {
                out[i] = r.buf[(h + kRingHdr + i) % r.cap];
            }
            r.tail = (h + kRingHdr + len) % r.cap;
            if (r.records > 0) r.records--;
            result = len;
        } else if (len > out_cap) {
            ESP_LOGW(TAG, "%s: record len=%u > cap=%u, dropped", r.name, (unsigned)len,
                     (unsigned)out_cap);
            r.tail = (h + kRingHdr + len) % r.cap;
            if (r.records > 0) r.records--;
        }
    }
    xSemaphoreGive(r.lock);
    return result;
}

void IntercomAudio::RingReset(Ring &r) {
    if (r.lock == nullptr) return;
    if (xSemaphoreTake(r.lock, portMAX_DELAY) == pdTRUE) {
        r.head = 0;
        r.tail = 0;
        r.records = 0;
        xSemaphoreGive(r.lock);
    }
}

void IntercomAudio::RingRelease(Ring &r, uint8_t *&owned_buffer) {
    if (r.lock == nullptr) return;
    xSemaphoreTake(r.lock, portMAX_DELAY);
    r.buf = nullptr;
    r.head = r.tail = r.records = 0;
    if (owned_buffer != nullptr) free(owned_buffer);
    owned_buffer = nullptr;
    xSemaphoreGive(r.lock);
}

// --------------------------------------------------------------------- lifecycle

IntercomAudio &IntercomAudio::GetInstance() {
    static IntercomAudio s_instance;
    return s_instance;
}

void IntercomAudio::RequestStop() {
    s_cancel_requested.store(true);
}

IntercomAudio::IntercomAudio() {
    lifecycle_lock_ = xSemaphoreCreateRecursiveMutexStatic(&sync_storage_[0]);
    RingInit(play_ring_, nullptr, kPlayRingCap, xSemaphoreCreateMutexStatic(&sync_storage_[1]), "play_ring");
    RingInit(tx_ring_, nullptr, kTxRingCap, xSemaphoreCreateMutexStatic(&sync_storage_[2]), "tx_ring");
    worker_stopped_ = xSemaphoreCreateBinaryStatic(&sync_storage_[3]);
}

IntercomAudio::~IntercomAudio() {
    // 状态在固定区，无堆资源可析构。
}

bool IntercomAudio::InitCodecs() {
    if (audio_workspace::owner.load() != audio_workspace::Owner::Intercom) return false;
    s_enc_bytes = static_cast<size_t>(opus_encoder_get_size(1));
    s_dec_bytes = static_cast<size_t>(opus_decoder_get_size(1));
    if (s_enc_bytes <= 0 || s_dec_bytes <= 0 ||
        s_enc_bytes > audio_workspace::kAuxBytes || s_dec_bytes > audio_workspace::kAuxBytes) {
        ESP_LOGE(TAG, "Opus states do not fit aux: enc=%u dec=%u cap=%u",
                 (unsigned)s_enc_bytes, (unsigned)s_dec_bytes,
                 (unsigned)audio_workspace::kAuxBytes);
        return false;
    }
    ESP_LOGI(TAG, "Opus state sizes: enc=%u dec=%u (shared aux, half-duplex)",
             (unsigned)s_enc_bytes, (unsigned)s_dec_bytes);
    return true;
}

// 调用前提：worker 空闲（work_ == Idle），aux 可安全覆写。
bool IntercomAudio::EnsureEncoder() {
    if (opus_enc_state_ != nullptr) return true;
    auto *state = reinterpret_cast<OpusEncoder *>(audio_workspace::aux());
    const int err = opus_encoder_init(state, kSampleRate, 1, OPUS_APPLICATION_VOIP);
    if (err != 0) {
        ESP_LOGE(TAG, "Opus encoder init failed: %d", err);
        return false;
    }
    // C3 单核：复杂度 0 保实时；32kbps 与 relay/PC 端一致；DTX 关（按住说话
    // 静音也要持续发包，否则服务器 1.8s 无音频释放信道）。
    opus_encoder_ctl(state, OPUS_SET_BITRATE_REQUEST, 32000);
    opus_encoder_ctl(state, OPUS_SET_COMPLEXITY_REQUEST, 0);
    opus_encoder_ctl(state, OPUS_SET_DTX_REQUEST, 0);
    opus_enc_state_ = state;
    opus_dec_state_ = nullptr;  // decoder 状态已被覆盖
    return true;
}

bool IntercomAudio::EnsureDecoder() {
    if (opus_dec_state_ != nullptr) return true;
    auto *state = reinterpret_cast<OpusDecoder *>(audio_workspace::aux());
    const int err = opus_decoder_init(state, kSampleRate, 1);
    if (err != 0) {
        ESP_LOGE(TAG, "Opus decoder init failed: %d", err);
        return false;
    }
    opus_dec_state_ = state;
    opus_enc_state_ = nullptr;  // encoder 状态已被覆盖
    return true;
}

void IntercomAudio::ReleaseCodecs() {
    opus_enc_state_ = nullptr;
    opus_dec_state_ = nullptr;
    s_enc_bytes = s_dec_bytes = 0;
}

esp_err_t IntercomAudio::Init() {
    if (lifecycle_lock_ == nullptr) lifecycle_lock_ = xSemaphoreCreateRecursiveMutexStatic(&sync_storage_[0]);
    if (play_ring_.lock == nullptr) play_ring_.lock = xSemaphoreCreateMutexStatic(&sync_storage_[1]);
    if (tx_ring_.lock == nullptr) tx_ring_.lock = xSemaphoreCreateMutexStatic(&sync_storage_[2]);
    if (worker_stopped_ == nullptr) worker_stopped_ = xSemaphoreCreateBinaryStatic(&sync_storage_[3]);
    if (lifecycle_lock_ == nullptr || play_ring_.lock == nullptr || tx_ring_.lock == nullptr ||
        worker_stopped_ == nullptr) return ESP_ERR_NO_MEM;
    if (worker_task_ != nullptr && bsp_owned_) return ESP_OK;

    if (!audio_workspace::acquire(audio_workspace::Owner::Intercom)) {
        ESP_LOGE(TAG, "Audio workspace still owned by another app");
        return ESP_ERR_NO_MEM;
    }
    workspace_owned_ = true;   // 拿到即记账（Deinit 靠它 release，与栈指针无关）
    // 🔴 2026-12-13：栈改由 xTaskCreate **从堆上动态分配**（见 kWorkerStack 注释的三次试错）。
    //   不再借 audio_workspace::storage（22KB 不够），也不再开静态数组（吃 DRAM）。
    worker_stack_ = nullptr;   // v1.19：栈在后面 heap_caps_malloc 分配
    esp_err_t ret = bsp_audio_init();
    if (ret != ESP_OK) {
        worker_stack_ = nullptr;
        workspace_owned_ = false;
        audio_workspace::release(audio_workspace::Owner::Intercom);
        return ret;
    }
    bsp_owned_ = true;
    codec_powered_ = true;
    // 录音/播放同 16kHz：只切一次格式（与小智的 24k 播放不同）。
    ret = bsp_audio_set_format(kSampleRate, kBitsPerSample, kChannels);
    if (ret != ESP_OK) {
        bsp_audio_deinit();
        bsp_owned_ = false;
        codec_powered_ = false;
        worker_stack_ = nullptr;
        workspace_owned_ = false;
        audio_workspace::release(audio_workspace::Owner::Intercom);
        return ret;
    }
    bsp_audio_set_volume(0);

    if (work_signal_ == nullptr) work_signal_ = xSemaphoreCreateBinaryStatic(&sync_storage_[4]);
    if (work_idle_ == nullptr) work_idle_ = xSemaphoreCreateBinaryStatic(&sync_storage_[5]);
    if (work_signal_ == nullptr || work_idle_ == nullptr) {
        bsp_audio_deinit();
        bsp_owned_ = false;
        codec_powered_ = false;
        worker_stack_ = nullptr;
        workspace_owned_ = false;
        audio_workspace::release(audio_workspace::Owner::Intercom);
        return ESP_ERR_NO_MEM;
    }
    auto fail_init = [this]() {
        if (pcm_scratch_) { free(pcm_scratch_); pcm_scratch_ = nullptr; }
        if (opus_scratch_) { free(opus_scratch_); opus_scratch_ = nullptr; }
        ReleaseCodecs();
        // v1.19：栈是手动 malloc 的，失败路径也要 free（否则漏 25KB）
        if (worker_stack_ != nullptr) { free(worker_stack_); worker_stack_ = nullptr; }
        bsp_audio_deinit(); bsp_owned_ = false; codec_powered_ = false;
        workspace_owned_ = false;
        audio_workspace::release(audio_workspace::Owner::Intercom);
        return ESP_ERR_NO_MEM;
    };
    if (!InitCodecs()) return fail_init();
    pcm_scratch_ = static_cast<uint8_t *>(malloc(kMaxPcmFrameBytes));
    opus_scratch_ = static_cast<uint8_t *>(malloc(kOpusFrameMaxBytes));
    play_ring_buf_ = static_cast<uint8_t *>(malloc(kPlayRingCap));
    tx_ring_buf_ = static_cast<uint8_t *>(malloc(kTxRingCap));
    if (pcm_scratch_ == nullptr || opus_scratch_ == nullptr ||
        play_ring_buf_ == nullptr || tx_ring_buf_ == nullptr) return fail_init();
    play_ring_.buf = play_ring_buf_;
    tx_ring_.buf = tx_ring_buf_;
    RingReset(play_ring_);
    RingReset(tx_ring_);
    while (xSemaphoreTake(work_signal_, 0) == pdTRUE) { }
    while (xSemaphoreTake(work_idle_, 0) == pdTRUE) { }
    while (xSemaphoreTake(worker_stopped_, 0) == pdTRUE) { }
    worker_quit_ = false;
    s_cancel_requested.store(false);
    work_ = Work::Idle;
    // 动态分配栈（2026-12-13 v1.19）：
    //   先试 heap_caps_malloc 指定 INTERNAL（8bit 可寻址）—— 能一定程度绕开碎片；
    //   失败再退回普通 malloc。两种都失败才算真没内存。
    //   xTaskCreateStatic 需要外部栈缓冲 + TCB，这里 TCB 用成员 worker_tcb_。
    void *stack_mem = heap_caps_malloc(kWorkerStack, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (stack_mem == nullptr) {
        ESP_LOGW(TAG, "heap_caps_malloc(%u) failed, fallback to malloc", (unsigned)kWorkerStack);
        stack_mem = malloc(kWorkerStack);
    }
    if (stack_mem == nullptr) {
        ESP_LOGE(TAG, "worker stack alloc failed (need %u contiguous, largest=%u)",
                 (unsigned)kWorkerStack,
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        worker_task_ = nullptr;
        return fail_init();
    }
    worker_stack_ = static_cast<StackType_t *>(stack_mem);
    worker_task_ = xTaskCreateStatic(WorkerEntry, "icm_audio",
                                     kWorkerStack / sizeof(StackType_t), this, 6,
                                     worker_stack_, &worker_tcb_);
    if (worker_task_ == nullptr) {
        free(worker_stack_);
        worker_stack_ = nullptr;
        return fail_init();
    }
    ESP_LOGI(TAG, "Intercom audio ready: stack=%u (heap_caps-allocated) free=%u largest=%u",
             (unsigned)kWorkerStack, (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    return ESP_OK;
}

bool IntercomAudio::Deinit() {
    StopRecording();
    AbortPlayback();

    if (worker_task_ != nullptr) {
        worker_quit_ = true;
        xSemaphoreGive(work_signal_);
        if (xSemaphoreTake(worker_stopped_, pdMS_TO_TICKS(4000)) != pdTRUE) {
            ESP_LOGE(TAG, "Audio worker did not exit; keeping all owned resources intact");
            return false;
        }
        vTaskDelete(worker_task_);
        worker_task_ = nullptr;
    }
    // 🔴🔴 2026-12-13 修「进小智重启 + 提示音频启动失败」：
    //   上一版把 worker_stack_ 改成 nullptr（栈改堆上动态分配），但这里原本用
    //   `if (worker_stack_ != nullptr)` 当「我持有 workspace」的判据 → 永远为假
    //   → **release 永远不执行** → owner 一直停在 Intercom →
    //   小智 acquire() 失败 → "Audio workspace still owned by another app" → 重启。
    //   改成用**独立的布尔标志**记录持有状态（与栈指针解耦）。
    if (workspace_owned_) {
        workspace_owned_ = false;
        audio_workspace::release(audio_workspace::Owner::Intercom);
    }
    // 2026-12-13 v1.19：栈改成 heap_caps_malloc 手动申请（xTaskCreateStatic），
    //   所以**必须在这里 free**，否则每次进对讲机漏 25KB。
    //   vTaskDelete 只删任务，不会释放我们手动给的栈缓冲。
    if (worker_stack_ != nullptr) {
        free(worker_stack_);
        worker_stack_ = nullptr;
    }

    ReleaseCodecs();
    if (pcm_scratch_) { free(pcm_scratch_); pcm_scratch_ = nullptr; }
    if (opus_scratch_) { free(opus_scratch_); opus_scratch_ = nullptr; }

    RingRelease(play_ring_, play_ring_buf_);
    RingRelease(tx_ring_, tx_ring_buf_);
    if (bsp_owned_) {
        bsp_audio_deinit();
        bsp_owned_ = false;
    }
    codec_powered_ = false;
    ESP_LOGI(TAG, "Intercom audio deinit. free=%u largest=%u",
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    return true;
}

bool IntercomAudio::WaitWorkIdle(uint32_t timeout_ms, const char *name) {
    if (worker_task_ == nullptr || work_ == Work::Idle) return true;
    const TickType_t started = xTaskGetTickCount();
    const TickType_t limit = pdMS_TO_TICKS(timeout_ms);
    while (work_ != Work::Idle) {
        const TickType_t elapsed = xTaskGetTickCount() - started;
        if (elapsed >= limit) break;
        xSemaphoreTake(work_idle_, limit - elapsed);
    }
    const bool ok = work_ == Work::Idle;
    if (!ok) ESP_LOGE(TAG, "%s: audio worker did not report idle in %ums", name, timeout_ms);
    return ok;
}

bool IntercomAudio::SetCodecPowered(bool on) {
    if (lifecycle_lock_ == nullptr) return false;
    xSemaphoreTakeRecursive(lifecycle_lock_, portMAX_DELAY);
    const bool ok = SetCodecPoweredLocked(on);
    xSemaphoreGiveRecursive(lifecycle_lock_);
    return ok;
}

bool IntercomAudio::SetCodecPoweredLocked(bool on) {
    if (worker_task_ == nullptr || !workspace_owned_) return false;
    if (on == codec_powered_) return true;
    if (!on) {
        // 只在 worker 完全空闲时断电，录音/播放中绝不拔电。
        if (work_ != Work::Idle || is_recording_ || is_playing_) return false;
        bsp_audio_set_volume(0);
        if (bsp_owned_) {
            bsp_audio_deinit();
            bsp_owned_ = false;
        }
        codec_powered_ = false;
        ESP_LOGI(TAG, "Codec powered down (intercom standby)");
        return true;
    }
    if (bsp_audio_init() != ESP_OK) {
        ESP_LOGE(TAG, "Codec power-up init failed");
        return false;
    }
    bsp_owned_ = true;
    if (bsp_audio_set_format(kSampleRate, kBitsPerSample, kChannels) != ESP_OK) {
        ESP_LOGE(TAG, "Codec power-up format failed");
        bsp_audio_deinit();
        bsp_owned_ = false;
        return false;
    }
    bsp_audio_set_volume(0);
    codec_powered_ = true;
    ESP_LOGI(TAG, "Codec powered up (intercom active)");
    return true;
}

// ---------------------------------------------------------------------- recording

bool IntercomAudio::StartRecording() {
    if (lifecycle_lock_ == nullptr || s_cancel_requested.load()) return false;
    xSemaphoreTakeRecursive(lifecycle_lock_, portMAX_DELAY);

    if (is_recording_) {
        xSemaphoreGiveRecursive(lifecycle_lock_);
        return true;
    }

    // 半双工：录音前必须停掉播放
    if (is_playing_ || work_ == Work::Play) {
        AbortPlayback();
    }

    if (work_ != Work::Idle) {
        ESP_LOGE(TAG, "Recorder deferred: previous audio work has not stopped");
        xSemaphoreGiveRecursive(lifecycle_lock_);
        return false;
    }
    if (!codec_powered_ && !SetCodecPoweredLocked(true)) {
        ESP_LOGE(TAG, "Recorder aborted: codec power-up failed");
        xSemaphoreGiveRecursive(lifecycle_lock_);
        return false;
    }
    // 半双工切换点：worker 空闲，aux 覆写安全
    if (!EnsureEncoder()) {
        ESP_LOGE(TAG, "Encoder state unavailable");
        xSemaphoreGiveRecursive(lifecycle_lock_);
        return false;
    }
    if (pcm_scratch_ == nullptr || opus_scratch_ == nullptr || tx_ring_buf_ == nullptr ||
        opus_enc_state_ == nullptr) {
        ESP_LOGE(TAG, "Record resources missing; Init() not done?");
        xSemaphoreGiveRecursive(lifecycle_lock_);
        return false;
    }
    if (worker_task_ == nullptr) {
        ESP_LOGE(TAG, "Audio worker not running; Init() failed earlier?");
        xSemaphoreGiveRecursive(lifecycle_lock_);
        return false;
    }

    RingReset(tx_ring_);
    bsp_audio_set_volume(0);
    if (bsp_audio_set_format(kSampleRate, kBitsPerSample, kChannels) != ESP_OK) {
        ESP_LOGE(TAG, "Recording codec format switch failed");
        xSemaphoreGiveRecursive(lifecycle_lock_);
        return false;
    }

    while (xSemaphoreTake(work_idle_, 0) == pdTRUE) { }
    is_recording_ = true;
    work_ = Work::Record;
    xSemaphoreGive(work_signal_);

    ESP_LOGI(TAG, "Recording started. free=%u largest=%u",
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    xSemaphoreGiveRecursive(lifecycle_lock_);
    return true;
}

void IntercomAudio::StopRecording() {
    if (lifecycle_lock_ == nullptr) return;
    xSemaphoreTakeRecursive(lifecycle_lock_, portMAX_DELAY);

    if (!is_recording_) {
        xSemaphoreGiveRecursive(lifecycle_lock_);
        return;
    }

    is_recording_ = false;
    const bool idle = (work_ != Work::Record) || WaitWorkIdle(kWorkIdleTimeoutMs, "StopRecording");

    // 松手后剩下的半帧没必要再发
    RingReset(tx_ring_);

    if (worker_task_ != nullptr) {
        ESP_LOGI(TAG, "Recording stopped (idle=%d, worker stack free %u bytes). free=%u", (int)idle,
                 (unsigned)(uxTaskGetStackHighWaterMark(worker_task_) * sizeof(StackType_t)),
                 (unsigned)esp_get_free_heap_size());
    }
    xSemaphoreGiveRecursive(lifecycle_lock_);
}

void IntercomAudio::RecordSection() {
    while (is_recording_ && opus_enc_state_ != nullptr && !s_cancel_requested.load()) {
        // bsp_audio_read 是阻塞读（60ms 一块必然返回），检查点足够密集。
        if (bsp_audio_read(pcm_scratch_, kEncPcmFrameBytes) != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        if (!is_recording_ || opus_enc_state_ == nullptr) break;

        const int n = opus_encode(reinterpret_cast<OpusEncoder *>(opus_enc_state_),
                                  reinterpret_cast<const int16_t *>(pcm_scratch_),
                                  static_cast<int>(kEncPcmFrameBytes / sizeof(int16_t)),
                                  opus_scratch_, static_cast<int32_t>(kOpusFrameMaxBytes));
        if (n > 0) {
            if (!RingPush(tx_ring_, opus_scratch_, static_cast<size_t>(n))) {
                ESP_LOGW(TAG, "TX ring full, dropping a frame");
            }
        } else {
            ESP_LOGW(TAG, "opus_encode failed: %d", n);
        }
    }
}

bool IntercomAudio::PopEncodedFrame(uint8_t *out, size_t out_cap, size_t *out_len) {
    const size_t n = RingPop(tx_ring_, out, out_cap);
    if (out_len) *out_len = n;
    return n > 0;
}

bool IntercomAudio::HasPendingEncoded() const {
    return RingCount(tx_ring_) > 0;
}

void IntercomAudio::ResetEncodedQueue() {
    RingReset(tx_ring_);
}

// ----------------------------------------------------------------------- playback

bool IntercomAudio::StartPlayback() {
    if (lifecycle_lock_ == nullptr || s_cancel_requested.load()) return false;
    xSemaphoreTakeRecursive(lifecycle_lock_, portMAX_DELAY);

    if (is_playing_ && work_ == Work::Play) {
        // 新一轮讲话的音频到达：取消上一轮 TALK_END 留下的排空退出标志。
        play_drain_ = false;
        ++play_epoch_;
        if (work_signal_ != nullptr) xSemaphoreGive(work_signal_);
        xSemaphoreGiveRecursive(lifecycle_lock_);
        return true;
    }

    // 半双工：播放前必须停掉录音
    if (is_recording_) {
        StopRecording();
    }

    if (work_ != Work::Idle) {
        ESP_LOGE(TAG, "Playback deferred: recorder has not stopped");
        xSemaphoreGiveRecursive(lifecycle_lock_);
        return false;
    }
    if (!codec_powered_ && !SetCodecPoweredLocked(true)) {
        ESP_LOGE(TAG, "Playback aborted: codec power-up failed");
        xSemaphoreGiveRecursive(lifecycle_lock_);
        return false;
    }
    // 半双工切换点：worker 空闲，aux 覆写安全
    if (!EnsureDecoder()) {
        ESP_LOGE(TAG, "Decoder state unavailable");
        xSemaphoreGiveRecursive(lifecycle_lock_);
        return false;
    }
    if (opus_scratch_ == nullptr || play_ring_buf_ == nullptr || opus_dec_state_ == nullptr) {
        ESP_LOGE(TAG, "Playback resources missing; Init() not done?");
        xSemaphoreGiveRecursive(lifecycle_lock_);
        return false;
    }
    if (worker_task_ == nullptr) {
        ESP_LOGE(TAG, "Audio worker not running");
        xSemaphoreGiveRecursive(lifecycle_lock_);
        return false;
    }

    bsp_audio_set_volume(0);
    if (bsp_audio_set_format(kSampleRate, kBitsPerSample, kChannels) != ESP_OK) {
        ESP_LOGE(TAG, "Playback codec format switch failed");
        xSemaphoreGiveRecursive(lifecycle_lock_);
        return false;
    }
    bsp_audio_set_volume(kPlaybackVolume);

    while (xSemaphoreTake(work_idle_, 0) == pdTRUE) { }
    ++play_epoch_;
    work_ = Work::Play;
    play_stop_ = false;
    play_drain_ = false;
    is_playing_ = true;
    xSemaphoreGive(work_signal_);

    ESP_LOGI(TAG, "Playback started. free=%u largest=%u",
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    xSemaphoreGiveRecursive(lifecycle_lock_);
    return true;
}

// 非阻塞软停（2026-12-16）：供 net_task 在 T_TALK_END 回调里直接调用。
// StopPlayback() 会原地等最多 2.8s 排空，卡住 50ms 收包循环会导致心跳/后续音频延迟；
// 这里只置 play_drain_ 并唤醒 worker，剩余尾音由 PlaySection 播完后自行退出。
void IntercomAudio::DrainPlayback() {
    if (lifecycle_lock_ == nullptr) return;
    xSemaphoreTakeRecursive(lifecycle_lock_, portMAX_DELAY);
    if (work_ != Work::Play || !is_playing_) {
        is_playing_ = false;
        play_drain_ = false;
        RingReset(play_ring_);
        bsp_audio_set_volume(0);
        xSemaphoreGiveRecursive(lifecycle_lock_);
        return;
    }
    play_drain_ = true;
    if (work_signal_ != nullptr) xSemaphoreGive(work_signal_);
    xSemaphoreGiveRecursive(lifecycle_lock_);
}

void IntercomAudio::StopPlayback() {
    if (lifecycle_lock_ == nullptr) return;
    xSemaphoreTakeRecursive(lifecycle_lock_, portMAX_DELAY);
    if (work_ != Work::Play) {
        is_playing_ = false;
        RingReset(play_ring_);
        xSemaphoreGiveRecursive(lifecycle_lock_);
        return;
    }

    // 软停：播完缓冲里剩余音频再退出（尾音不被切断）
    play_drain_ = true;
    xSemaphoreGive(work_signal_);

    TickType_t progressed_at = xTaskGetTickCount();
    while (work_ != Work::Idle && !s_cancel_requested.load()) {
        if (xTaskGetTickCount() - progressed_at >= pdMS_TO_TICKS(kPlaybackDrainTimeoutMs)) break;
        xSemaphoreTake(work_idle_, pdMS_TO_TICKS(50));
    }
    bool idle = work_ == Work::Idle;
    if (!idle) {
        play_stop_ = true;
        xSemaphoreGive(work_signal_);
        idle = WaitWorkIdle(kPlaybackAbortTimeoutMs, "StopPlayback(force)");
    }
    is_playing_ = false;
    bsp_audio_set_volume(0);
    RingReset(play_ring_);

    ESP_LOGI(TAG, "Playback stopped (drained=%d). free=%u", (int)idle,
             (unsigned)esp_get_free_heap_size());
    xSemaphoreGiveRecursive(lifecycle_lock_);
}

void IntercomAudio::AbortPlayback() {
    if (lifecycle_lock_ == nullptr) return;
    xSemaphoreTakeRecursive(lifecycle_lock_, portMAX_DELAY);
    if (work_ != Work::Play) {
        is_playing_ = false;
        RingReset(play_ring_);
        bsp_audio_set_volume(0);
        xSemaphoreGiveRecursive(lifecycle_lock_);
        return;
    }

    is_playing_ = false;
    play_stop_ = true;
    play_drain_ = false;
    bsp_audio_set_volume(0);
    RingReset(play_ring_);
    xSemaphoreGive(work_signal_);

    const bool idle = WaitWorkIdle(kPlaybackAbortTimeoutMs, "AbortPlayback");

    ESP_LOGI(TAG, "Playback aborted (idle=%d). free=%u", (int)idle,
             (unsigned)esp_get_free_heap_size());
    xSemaphoreGiveRecursive(lifecycle_lock_);
}

void IntercomAudio::PlaySection() {
    bool primed = false;
    TickType_t starved_since = 0;
    // 与音乐/小智一致的高通+限幅，防止大音量爆音
    SpeakerDsp dsp;
    while (!play_stop_ && !s_cancel_requested.load()) {
        if (!primed) {
            const size_t queued = RingCount(play_ring_);
            if (queued == 0 && play_drain_) break;
            if (!play_drain_ && queued < kPlaybackPrebufferFrames) {
                if (work_signal_) xSemaphoreTake(work_signal_, pdMS_TO_TICKS(5));
                else vTaskDelay(pdMS_TO_TICKS(5));
                continue;
            }
            primed = queued > 0;
        }

        const size_t got = RingPop(play_ring_, opus_scratch_, kOpusFrameMaxBytes);
        if (got == 0) {
            if (play_drain_ && !HasPendingPlayback()) break;
            const TickType_t now_ticks = xTaskGetTickCount();
            if (!starved_since) starved_since = now_ticks ? now_ticks : 1;
            // 超过 500ms 无新帧才重进预缓冲（对讲机句间停顿短，不重攒）
            if (now_ticks - starved_since >= pdMS_TO_TICKS(500)) {
                primed = false;
                starved_since = 0;
            }
            if (work_signal_) xSemaphoreTake(work_signal_, pdMS_TO_TICKS(5));
            else vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        starved_since = 0;

        const int frames = opus_decode(reinterpret_cast<OpusDecoder *>(opus_dec_state_),
            opus_scratch_, static_cast<int32_t>(got), reinterpret_cast<int16_t *>(pcm_scratch_),
            static_cast<int>(kMaxPcmFrameBytes / sizeof(int16_t)), 0);
        if (frames > 0 && !play_stop_) {
            const size_t bytes = static_cast<size_t>(frames) * sizeof(int16_t);
            dsp.configure(static_cast<uint32_t>(kSampleRate), bsp_audio_get_master_volume());
            dsp.process(reinterpret_cast<int16_t *>(pcm_scratch_), static_cast<size_t>(frames));
            if (bsp_audio_write(pcm_scratch_, bytes) != ESP_OK) {
                ESP_LOGE(TAG, "I2S playback write failed (%u bytes)", (unsigned)bytes);
                break;
            }
        } else if (frames < 0) {
            ESP_LOGW(TAG, "Opus decode failed: %d (%u-byte frame)", frames, (unsigned)got);
        }
    }
}

void IntercomAudio::PushIncomingAudio(const uint8_t *opus_data, size_t len) {
    if (opus_data == nullptr || len == 0 || len > kOpusFrameMaxBytes) return;

    // 队列满时短暂等待（利用 UDP 背压吸收突发）；仍满则丢帧。
    const TickType_t wait_started = xTaskGetTickCount();
    const TickType_t wait_ticks = pdMS_TO_TICKS(kPlaybackEnqueueWaitMs);
    while (!RingPush(play_ring_, opus_data, len)) {
        if (play_stop_ || xTaskGetTickCount() - wait_started >= wait_ticks) {
            ESP_LOGW(TAG, "Playback ring full after %ums wait (%u/%u), frame dropped",
                     (unsigned)kPlaybackEnqueueWaitMs, (unsigned)RingUsed(play_ring_),
                     (unsigned)kPlayRingCap);
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    // 立刻唤醒工作线程
    if (work_signal_ != nullptr) xSemaphoreGive(work_signal_);
}

bool IntercomAudio::HasPendingPlayback() const {
    return RingCount(play_ring_) > 0;
}

void IntercomAudio::WorkerEntry(void *arg) {
    static_cast<IntercomAudio *>(arg)->WorkerLoop();
}

void IntercomAudio::WorkerLoop() {
    ESP_LOGI(TAG, "Intercom audio worker running (stack %u bytes)", (unsigned)kWorkerStack);

    while (!worker_quit_) {
        if (xSemaphoreTake(work_signal_, pdMS_TO_TICKS(500)) != pdTRUE) continue;
        if (worker_quit_) break;

        const Work finished = work_;
        if (finished == Work::Record) {
            RecordSection();
        } else if (finished == Work::Play) {
            PlaySection();
        }
        if (finished == Work::Play) {
            // 先静音再发布 Work::Idle：bsp_audio_set_volume 走 I2C 会阻塞切任务，
            // 若先置 Idle 再静音，新到的 StartPlayback 会把音量设回 100 并启动播放，
            // 随后被这里迟到的静音清 0。用 epoch 识别静音期间到达的新播放并接着播。
            const uint32_t epoch = play_epoch_.load();
            bsp_audio_set_volume(0);
            if (play_epoch_.load() != epoch && !play_stop_.load() &&
                !s_cancel_requested.load()) {
                bsp_audio_set_volume(kPlaybackVolume);
                continue;
            }
        }
        is_recording_ = false;
        is_playing_ = false;
        work_ = Work::Idle;
        xSemaphoreGive(work_idle_);
    }

    ESP_LOGI(TAG, "Intercom audio worker exiting (stack free %u bytes)",
             (unsigned)(uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t)));
    if (worker_stopped_ != nullptr) xSemaphoreGive(worker_stopped_);
    vTaskSuspend(NULL);
}

void IntercomAudio::Reset() {
    StopRecording();
    AbortPlayback();
}

} // namespace intercom
