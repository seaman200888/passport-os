// 对讲机 (Intercom) 设备端应用：公网聊天室 + PTT 半双工。
//
// 服务器：UDP relay（自建，地址通过 INTERCOM_SERVER_HOST / INTERCOM_SERVER_PORT 配置）。
// 规则（2026-12-17 R446 主人口径）：
//   ① 房间号服务器分配 6 位；进房不限；每台设备至多同时拥有 2 个常驻房间。
//   ② 设备端彻底取消解散房间（防反复建房刷靓号）；人走房留，废弃房在服务端后台清理。
//   ③ 公共房 666666/888888/999999 常驻、无密码、不可改密/解散。
//   ④ 建房可选「免密码 / 设置 6 位数字密码」；房主可在房间菜单修改或取消密码。
//   ⑤ PTT 长按上键讲话、松手收听，同一时刻仅 1 人可讲（服务器仲裁）。
//   ⑥ 输码页短按上下改数字、短按确定下一格；长按上/下回上一格 / 到下一格（按住连移）。
//
// 交互（240×320 无触摸 + 上/下/确定 3 键）：
//   菜单/列表页：上下选择，短按确定进入，长按确定返回。
//   房间页：长按上键 = 讲话（松手收听）；上/下短按 = 音量 ±10%（1.5s 浮层）；
//           长按下键 = 查看成员列表（松开即回，人多分页）；
//           短按确定 = 房间菜单（客人：查看成员/频道信息/退出；房主：查看成员/修改密码/退出）；
//           长按确定 = 正常退出房间（不解散、不踢人）。
// 音频：独立 IntercomAudio 服务（16kHz 录音 opus 编码 60ms/帧；收包解码原生
// 16k 播放），音量复用全机 settings_set_volume / bsp_audio_get_master_volume。
#include "apps/intercom/app_intercom.h"
#include "apps/home/home_profile.h"
#include "apps/intercom/intercom_audio.h"
#include "apps/intercom/intercom_names.h"
#include "apps/intercom/intercom_proto.h"
#include "apps/intercom/intercom_ptt.h"
#include "apps/intercom/intercom_room.h"
#include "app_fonts.h"
#include "bsp_battery.h"
#include "bsp_button.h"
#include "bsp_display.h"
#include "launcher/app_registry.h"
#include "launcher/night_sleep_plan.h"
#include "launcher/settings.h"
#include "wifi_manager.h"
#include "ui/pixel_scene.h"
#include "ui_pixel.h"
#include "ui/status_wifi.h"
#include "ui_sfx.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace intercom_app {
using namespace intercom;  // T_* 帧类型 / Send / NetInit 等协议符号
namespace {

constexpr char kTag[] = "intercom";

// ---- 页面 ----
enum class Page : uint8_t {
    Menu, Public, MyRooms, Code, Room,
    RoomMenu, CreateMenu, ChannelInfo, Members, Busy
};
enum class CodeMode : uint8_t { Join, JoinPwd, CreatePwd, ChangePwd };
enum class Pending : uint8_t {
    None, PublicList, MyRooms, Join, Create, SetPassword, QueryMembers, NetFail
};

// PTT 半双工状态机（2026-12-16 重构）：
//   所有迁移都经 s_ptt_mutex 串行进入 IntercomPtt，返回动作位掩码统一执行。
IntercomPtt s_ptt;
std::mutex s_ptt_mutex;
bool s_ptt_simulated = false;      // 串口 '{' 注入的长按（mv=0xFFFF），跳过物理 ADC 对账
uint8_t s_up_release_ticks = 0;    // 物理上键松开消抖计数（30ms × 4 ≈ 120ms）
uint8_t s_down_release_ticks = 0;  // 物理下键松开消抖计数（成员页长按对账）
constexpr int kUpKeyMaxMv = 150;   // 与 BSP_BTN_MV_TABLE[0] = {0, 150} 一致
constexpr int kDownKeyMaxMv = 450; // 与 BSP_BTN_MV_TABLE[1] = {150, 450} 一致

constexpr size_t kMaxPublicRooms = 3;   // 公共房固定 3 个
constexpr size_t kMaxMyRooms = 2;       // 建房额度 2
constexpr size_t kMaxMenuItems = 3;
constexpr int64_t kVolumeOverlayUs = 1500 * 1000;  // 音量浮层 1.5s 自动消失

// ---- 全局 UI/状态（仅 UI 任务访问）----
Page s_page = Page::Menu;
CodeMode s_code_mode = CodeMode::Join;
Pending s_pending = Pending::None;
// 幂等请求丢包重发状态（仅 Page::Busy 等待期间生效；CREATE 非幂等不参与重发）
uint8_t s_req_type = 0;
uint32_t s_req_room_id = 0;
uint8_t s_req_payload[16] = {};
size_t s_req_len = 0;
int s_req_retries = 0;
uint32_t s_req_sent_ms = 0;
uint32_t s_room_id = 0;
bool s_room_is_owner = false;      // 当前房间是否本人创建（JOIN_OK/CREATE_OK 下发）
bool s_room_has_pwd = false;       // 当前房间是否已设密码
int s_room_members = -1;           // 当前房间最近一次 MEMBERS 人数（-1 = 尚未收到）
bool s_audio_ok = false;
bool s_net_ok = false;
std::atomic<bool> s_running{false};
std::atomic<int64_t> s_last_voice_us{0};
std::atomic<bool> s_codec_standby{false};  // 是否已切入 30min 深度待命（关 Codec + Wi-Fi LOW_POWER）

int s_menu_sel = 0;
int s_list_sel = 0;
int s_roommenu_sel = 0;
int s_createmenu_sel = 0;
char s_join_room_cache[8] = {};      // 密码输码页对应房号（UI 任务写）
char s_talker_cache[9] = {};         // 当前讲话者短 ID（s_ptt_mutex 保护）
char s_talker_name[intercom::kNicknameBufSize] = {};
size_t s_public_count = 0;
struct PublicRoom { char id[8]; int members; } s_public_rooms[kMaxPublicRooms];
size_t s_my_count = 0;
intercom::RoomEntry s_my_rooms[kMaxMyRooms];

// 音量浮层
uint8_t s_volume = 70;
int64_t s_vol_hide_at_us = 0;
lv_obj_t *s_vol_card = nullptr;
lv_obj_t *s_vol_label = nullptr;
lv_obj_t *s_vol_fill = nullptr;

// 成员列表
intercom::MemberEntry s_mem_items[intercom::kMemberPageSize];
int s_mem_total = 0;
int s_mem_offset = 0;
int s_mem_count = 0;
bool s_mem_loading = false;
bool s_mem_hold_mode = false;        // true=长按下键临时查看（松开即回）；false=菜单进入

// 输码（房号与密码均固定 6 位 + 「✓ 完成」按钮；改密页另有「取消密码」按钮）
intercom::PasswordEditor s_pwd;      // 定长 6 位数字（0..9 循环，末位为 0 也完整提交）
int s_code_focus = 0;                // 0..5 = 数字格；6 = 完成；7 = 取消密码（仅 ChangePwd）
int8_t s_code_hold_dir = 0;          // 长按上下移格方向（-1 左移 / +1 右移 / 0 未长按）
int64_t s_code_hold_next_us = 0;     // 长按连移下一次触发时间戳

// 房间页动态 label
lv_obj_t *s_members_label = nullptr;
lv_obj_t *s_status_label = nullptr;
lv_obj_t *s_hint_label = nullptr;
lv_obj_t *s_code_slots[6]{};
lv_obj_t *s_code_done_card = nullptr;
lv_obj_t *s_code_clear_card = nullptr;

// UI 对象
lv_obj_t *screen = nullptr;
lv_obj_t *heading = nullptr;
lv_obj_t *page_root = nullptr;
lv_obj_t *footer_primary = nullptr;
lv_obj_t *footer_secondary = nullptr;
lv_obj_t *wifi_bars[3]{};
ui_pixel_battery_t battery{};
lv_timer_t *ui_timer = nullptr;
lv_timer_t *tx_timer = nullptr;

// ---- 网络事件 → UI 状态桥梁（net 任务写、UI tick 读）----
struct NetState {
    std::mutex m;
    bool joined = false;
    bool created = false;
    bool left = false;
    bool kicked = false;
    bool err = false;
    bool public_ready = false;
    bool myrooms_ready = false;
    bool pwd_ok = false;
    bool pwd_has = false;
    bool mem_ready = false;
    bool down = false;
    bool is_owner = false;
    bool has_pwd = false;
    int members = -1;
    int mem_total = 0;
    int mem_offset = 0;
    bool mem_is_owner = false;
    size_t mem_count = 0;
    intercom::MemberEntry mem_items[intercom::kMemberPageSize]{};
    char room[8] = {};
    char err_text[64] = {};
    char public_list[96] = {};
    char my_rooms[96] = {};
};
NetState *s_net = nullptr;

// ---- PTT 状态机辅助（任意任务可调）----
uint32_t now_ms() {
    return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

template <typename Fn>
uint8_t step_ptt(Fn &&fn) {
    std::lock_guard<std::mutex> lock(s_ptt_mutex);
    const uint8_t actions = fn(s_ptt);
    std::memcpy(s_talker_cache, s_ptt.talker(), sizeof(s_talker_cache));
    if (s_talker_cache[0] == '\0') s_talker_name[0] = '\0';
    return actions;
}

IntercomPtt::State ptt_state() {
    std::lock_guard<std::mutex> lock(s_ptt_mutex);
    return s_ptt.state();
}

void copy_talker_cache(char out[9]) {
    std::lock_guard<std::mutex> lock(s_ptt_mutex);
    std::memcpy(out, s_talker_cache, sizeof(s_talker_cache));
}

template <typename Fn>
uint8_t step_ptt_named(const char *id, const char *name, Fn &&fn) {
    std::lock_guard<std::mutex> lock(s_ptt_mutex);
    const uint8_t actions = fn(s_ptt);
    std::memcpy(s_talker_cache, s_ptt.talker(), sizeof(s_talker_cache));
    if (s_talker_cache[0] == '\0') {
        s_talker_name[0] = '\0';
    } else if (IntercomPtt::same_talker(s_talker_cache, id)) {
        intercom::sanitize_nickname(s_talker_name, sizeof(s_talker_name), name);
    }
    return actions;
}

void copy_talker_name(char out[intercom::kNicknameBufSize]) {
    std::lock_guard<std::mutex> lock(s_ptt_mutex);
    std::memcpy(out, s_talker_name, sizeof(s_talker_name));
}

void self_short_id(char out[9]) {
    std::snprintf(out, 9, "%02X%02X%02X%02X",
                  intercom::g_device_id[0], intercom::g_device_id[1],
                  intercom::g_device_id[2], intercom::g_device_id[3]);
}

void payload_short_id(const uint8_t *payload, size_t len, char out[9]) {
    const size_t take = (payload && len < 8) ? len : (payload ? 8 : 0);
    if (take > 0) std::memcpy(out, payload, take);
    out[take] = '\0';
}

void draw_room_status();

void note_voice_activity() {
    s_last_voice_us.store(esp_timer_get_time(), std::memory_order_release);
}

void set_intercom_standby(bool standby) {
    if (s_codec_standby.load(std::memory_order_acquire) == standby) return;
    auto &audio = IntercomAudio::GetInstance();
    if (standby) {
        if (!audio.SetCodecPowered(false)) return;
        WifiManager::GetInstance().SetPowerSaveLevel(WifiPowerSaveLevel::LOW_POWER);
        s_codec_standby.store(true, std::memory_order_release);
        ESP_LOGI(kTag, "Intercom standby: codec off, Wi-Fi LOW_POWER (UDP still listening)");
    } else {
        audio.SetCodecPowered(true);
        WifiManager::GetInstance().SetPowerSaveLevel(WifiPowerSaveLevel::BALANCED);
        s_codec_standby.store(false, std::memory_order_release);
        ESP_LOGI(kTag, "Intercom active: codec on, Wi-Fi BALANCED");
    }
}

void wake_from_standby() {
    if (s_codec_standby.load(std::memory_order_acquire)) set_intercom_standby(false);
}

void execute_ptt_actions(uint8_t actions) {
    if (actions == IntercomPtt::None) return;
    auto &audio = IntercomAudio::GetInstance();
    if (actions & IntercomPtt::ResetPlayback) audio.AbortPlayback();
    if (actions & IntercomPtt::StopRecording) audio.StopRecording();
    if (actions & IntercomPtt::StartRecording) {
        if (!audio.StartRecording()) {
            ESP_LOGW(kTag, "StartRecording failed; releasing PTT");
            const uint8_t undo = step_ptt([](IntercomPtt &p) { return p.abort_local(); });
            if (undo & IntercomPtt::SendPttOff && s_room_id != 0) {
                intercom::Send(T_PTT_OFF, s_room_id);
            }
            return;
        }
    }
    if (actions & IntercomPtt::DrainPlayback) audio.DrainPlayback();
    if (actions & IntercomPtt::SendPttOff && s_room_id != 0) {
        intercom::Send(T_PTT_OFF, s_room_id);
    }
    if (actions & IntercomPtt::SendPttOn && s_room_id != 0 && s_net_ok) {
        intercom::Send(T_PTT_ON, s_room_id);
    }
}

void release_ptt() {
    execute_ptt_actions(step_ptt([](IntercomPtt &p) { return p.release(); }));
}

// ---- UI 基础 ----
void refresh();
void set_footer(const char *first, const char *second) {
    if (footer_primary) ui_pixel_label_set_text(footer_primary, first);
    if (footer_secondary) ui_pixel_label_set_text(footer_secondary, second);
}

lv_obj_t *make_label(lv_obj_t *parent, const char *text, int x, int y, int w, int h,
                     uint32_t color, const lv_font_t *font = &buddy_font_16,
                     lv_text_align_t align = LV_TEXT_ALIGN_LEFT,
                     lv_label_long_mode_t mode = LV_LABEL_LONG_DOT) {
    auto *o = ui_pixel_label(parent, text, font, color);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_label_set_long_mode(o, mode);
    lv_obj_set_style_text_align(o, align, 0);
    return o;
}

lv_obj_t *make_card(lv_obj_t *parent, int x, int y, int w, int h, int radius = -1) {
    auto *c = lv_obj_create(parent);
    lv_obj_remove_style_all(c);
    lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(c, x, y);
    lv_obj_set_size(c, w, h);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(c, lv_color_hex(UI_SURFACE), 0);
    lv_obj_set_style_border_width(c, 1, 0);
    lv_obj_set_style_border_color(c, lv_color_hex(UI_BORDER), 0);
    if (radius < 0) radius = ui_theme_is_studio() ? 8 : 0;
    if (radius > 0) lv_obj_set_style_radius(c, radius, 0);
    return c;
}

// ---- 声波动效（12 根竖条，复用 30ms audio_tx_tick 驱动）----
constexpr int kWaveBars = 12;
constexpr int kWaveW = 8;
constexpr int kWaveGap = 5;
constexpr int kWaveH = 24;
constexpr int kWaveMinH = 4;
lv_obj_t *s_wave_bars[kWaveBars]{};
uint16_t s_wave_phase = 0;
int s_wave_base_y = 0;

static int wave_envelope(int i) {
    const float x = (static_cast<float>(i) - (kWaveBars - 1) / 2.0f) /
                    ((kWaveBars - 1) / 2.0f);
    const float ax = x < 0 ? -x : x;
    const float e = 1.0f - 0.65f * (ax * ax);
    return static_cast<int>(e * 1000.0f);
}

static int wave_jitter(int i, uint16_t phase) {
    const uint32_t h = (static_cast<uint32_t>(i) * 2654435761u) ^
                       (static_cast<uint32_t>(phase) * 40503u);
    return static_cast<int>((h >> 16) % 1000);
}

static void wave_create(lv_obj_t *parent, int base_y) {
    s_wave_base_y = base_y;
    const int total_w = kWaveBars * kWaveW + (kWaveBars - 1) * kWaveGap;
    const int x0 = (216 - total_w) / 2;
    for (int i = 0; i < kWaveBars; ++i) {
        auto *bar = make_card(parent, x0 + i * (kWaveW + kWaveGap),
                              base_y + (kWaveH - kWaveMinH),
                              kWaveW, kWaveMinH);
        lv_obj_set_style_radius(bar, 2, 0);
        s_wave_bars[i] = bar;
    }
}

static void wave_tick() {
    if (s_wave_bars[0] == nullptr) return;
    const auto ptt = ptt_state();
    ++s_wave_phase;

    uint32_t color;
    int step;
    if (ptt == IntercomPtt::State::Talking) {
        color = UI_SUCCESS;
        step = 2;
    } else if (ptt == IntercomPtt::State::Requesting) {
        color = UI_AMBER;
        step = 3;
    } else {
        color = UI_TEXT_DIM;
        step = 0;
    }

    for (int i = 0; i < kWaveBars; ++i) {
        lv_obj_t *bar = s_wave_bars[i];
        if (!bar) continue;
        int h = kWaveMinH;
        if (step > 0) {
            const uint16_t ph = (s_wave_phase / static_cast<uint16_t>(step)) * 60u;
            const int amp = wave_envelope(i);
            const int jit = wave_jitter(i, ph);
            const int span = kWaveH - kWaveMinH;
            h = kWaveMinH + (span * amp * (300 + jit * 700 / 1000)) / 1000000;
            if (h > kWaveH) h = kWaveH;
            if (h < kWaveMinH) h = kWaveMinH;
        }
        lv_obj_set_height(bar, h);
        lv_obj_set_y(bar, (s_wave_base_y + kWaveH) - h);
        lv_obj_set_style_bg_color(bar, lv_color_hex(color), 0);
    }
}

void set_border(lv_obj_t *obj, uint32_t hex) {
    if (!obj) return;
    const lv_color_t next = lv_color_hex(hex);
    if (!lv_color_eq(lv_obj_get_style_border_color(obj, LV_PART_MAIN), next)) {
        lv_obj_set_style_border_color(obj, next, 0);
    }
}

void reset_page_root() {
    if (page_root) {
        lv_obj_delete(page_root);
        page_root = nullptr;
    }
    page_root = lv_obj_create(screen);
    lv_obj_remove_style_all(page_root);
    lv_obj_set_pos(page_root, 0, 0);
    lv_obj_set_size(page_root, 240, 320);
    lv_obj_remove_flag(page_root, LV_OBJ_FLAG_SCROLLABLE);
    s_members_label = s_status_label = s_hint_label = nullptr;
    s_code_done_card = s_code_clear_card = nullptr;
    s_code_hold_dir = 0;  // 任何页面切换都立即停止输码页长按连移
    for (auto *&bar : s_wave_bars) bar = nullptr;
    for (auto *&slot : s_code_slots) slot = nullptr;
}

// ---- 音量浮层（挂在 screen 上，不随 page_root 重建销毁）----
void hide_volume_overlay() {
    s_vol_hide_at_us = 0;
    if (s_vol_card) lv_obj_add_flag(s_vol_card, LV_OBJ_FLAG_HIDDEN);
}

void adjust_volume(int delta) {
    s_volume = intercom::clamp_volume(static_cast<int>(s_volume) + delta);
    settings_set_volume(s_volume);  // 写 NVS + bsp_audio_set_master_volume，下一帧音频即生效
    if (s_vol_label) {
        char line[24];
        std::snprintf(line, sizeof(line), "音量  %d%%", static_cast<int>(s_volume));
        ui_pixel_label_set_text(s_vol_label, line);
    }
    if (s_vol_fill) {
        const int w = s_volume == 0 ? 2 : (172 * static_cast<int>(s_volume)) / 100;
        lv_obj_set_width(s_vol_fill, w);
    }
    if (s_vol_card) {
        lv_obj_remove_flag(s_vol_card, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_vol_card);
    }
    s_vol_hide_at_us = esp_timer_get_time() + kVolumeOverlayUs;
}

// ---- 页面 ----
void show_busy(const char *text) {
    s_page = Page::Busy;
    reset_page_root();
    ui_pixel_label_set_text(heading, "对讲机");
    auto *card = make_card(page_root, 12, 100, 216, 90);
    make_label(card, text, 0, 22, 216, 44, UI_TEXT_DIM, &buddy_font_16, LV_TEXT_ALIGN_CENTER,
               LV_LABEL_LONG_WRAP);
    set_footer("", "长按确定返回");
}

void show_menu() {
    s_page = Page::Menu;
    s_menu_sel = 0;
    s_pending = Pending::None;
    s_room_members = -1;
    s_mem_hold_mode = false;
    hide_volume_overlay();
    reset_page_root();
    ui_pixel_label_set_text(heading, "对讲机");
    static constexpr const char *kMenu[kMaxMenuItems] = {
        "公共频道", "我的房间", "输入房号进入",
    };
    for (int i = 0; i < kMaxMenuItems; ++i) {
        auto *card = make_card(page_root, 12, 60 + i * 40, 216, 32);
        make_label(card, kMenu[i], 12, 6, 160, 20, UI_TEXT);
    }
    if (lv_obj_get_child(page_root, 0)) set_border(lv_obj_get_child(page_root, 0), UI_AMBER);
    set_footer("上下选择 · 确定进入", "长按确定返回");
}

void show_public() {
    s_page = Page::Public;
    s_list_sel = 0;
    reset_page_root();
    ui_pixel_label_set_text(heading, "公共频道");
    if (s_public_count == 0) {
        make_label(page_root, "暂无公共频道", 12, 140, 216, 24, UI_TEXT_DIM, &buddy_font_16,
                   LV_TEXT_ALIGN_CENTER);
        set_footer("", "长按确定返回");
        return;
    }
    for (size_t i = 0; i < s_public_count; ++i) {
        auto *card = make_card(page_root, 12, 80 + static_cast<int>(i) * 42, 216, 34);
        make_label(card, s_public_rooms[i].id, 12, 7, 110, 20, UI_TEXT);
        char line[40];
        std::snprintf(line, sizeof(line), "%d 人在线", s_public_rooms[i].members);
        make_label(card, line, 122, 7, 82, 20, UI_TEXT_DIM, &buddy_font_16, LV_TEXT_ALIGN_RIGHT);
    }
    if (lv_obj_get_child(page_root, 0)) set_border(lv_obj_get_child(page_root, 0), UI_AMBER);
    set_footer("上下选择 · 确定进入", "长按确定返回");
}

// 我的房间列表（R446：新建房间可选密码；已有房间显示 [密] 标识）
void show_myrooms() {
    s_page = Page::MyRooms;
    s_list_sel = 0;
    reset_page_root();
    ui_pixel_label_set_text(heading, "我的房间");
    {
        auto *card = make_card(page_root, 12, 60, 216, 34);
        make_label(card, "＋ 新建房间", 12, 7, 190, 20, UI_ACCENT);
    }
    for (size_t i = 0; i < s_my_count; ++i) {
        auto *card = make_card(page_root, 12, 60 + static_cast<int>(i + 1) * 42, 216, 34);
        char line[40];
        std::snprintf(line, sizeof(line), "%s%s", s_my_rooms[i].id,
                      s_my_rooms[i].has_pwd ? " [密]" : "");
        make_label(card, line, 12, 7, 116, 20, UI_TEXT);
        std::snprintf(line, sizeof(line), "%d 人在线", s_my_rooms[i].members);
        make_label(card, line, 126, 7, 78, 20, UI_TEXT_DIM, &buddy_font_16, LV_TEXT_ALIGN_RIGHT);
    }
    if (lv_obj_get_child(page_root, 0)) set_border(lv_obj_get_child(page_root, 0), UI_AMBER);
    set_footer("上下选择 · 确定进入", "长按确定返回");
}

// 新建房间方式（R446：免密码 / 设置 6 位数字密码）
void show_create_menu() {
    s_page = Page::CreateMenu;
    s_createmenu_sel = 0;
    reset_page_root();
    ui_pixel_label_set_text(heading, "新建房间");
    static constexpr const char *kTitles[2] = {"免密码房间", "设置密码"};
    static constexpr const char *kSubs[2] = {"输入房号即可进入", "6 位数字，凭密码进入"};
    for (int i = 0; i < 2; ++i) {
        auto *card = make_card(page_root, 12, 76 + i * 58, 216, 48);
        make_label(card, kTitles[i], 12, 5, 192, 20, UI_TEXT);
        make_label(card, kSubs[i], 12, 25, 192, 20, UI_TEXT_DIM);
    }
    if (lv_obj_get_child(page_root, 0)) set_border(lv_obj_get_child(page_root, 0), UI_AMBER);
    set_footer("上下选择 · 确定进入", "长按确定返回");
}

// 输码页（房号 / 密码均固定 6 位）
void code_draw_digits() {
    for (int i = 0; i < 6; ++i) {
        lv_obj_t *label = s_code_slots[i];
        if (!label) continue;
        char c[2] = {static_cast<char>('0' + s_pwd.digits[i]), 0};
        ui_pixel_label_set_text(label, c);
        lv_obj_t *slot = lv_obj_get_parent(label);
        if (slot) set_border(slot, i == s_code_focus ? UI_AMBER : UI_BORDER);
    }
    if (s_code_done_card) set_border(s_code_done_card, s_code_focus == 6 ? UI_AMBER : UI_BORDER);
    if (s_code_clear_card) set_border(s_code_clear_card, s_code_focus == 7 ? UI_AMBER : UI_BORDER);

    const char *back_hint = (s_code_mode == CodeMode::Join) ? "长按确定返回" : "长按确定取消";
    if (s_code_focus <= 5) {
        set_footer("短按改数 · 长按上下移格",
                   s_code_mode == CodeMode::Join ? "确定下一格 · 长按确定返回" : "确定下一格 · 长按确定取消");
    } else if (s_code_mode == CodeMode::Join) {
        set_footer("确定提交进入", back_hint);
    } else {
        set_footer("确定提交（6 位）", back_hint);
    }
}

void show_code(CodeMode mode) {
    s_page = Page::Code;
    s_code_mode = mode;
    s_code_focus = 0;
    s_pwd.reset();
    reset_page_root();
    switch (mode) {
    case CodeMode::Join:
        ui_pixel_label_set_text(heading, "进入房间");
        make_label(page_root, "输入 6 位房间号", 12, 66, 216, 20, UI_TEXT);
        make_label(page_root, "房主建房后告诉你房号", 12, 88, 216, 20, UI_TEXT_DIM);
        break;
    case CodeMode::JoinPwd:
        ui_pixel_label_set_text(heading, "进入房间");
        make_label(page_root, "输入 6 位房间密码", 12, 66, 216, 20, UI_TEXT);
        make_label(page_root, "房主设置的 6 位数字", 12, 88, 216, 20, UI_TEXT_DIM);
        break;
    case CodeMode::CreatePwd:
        ui_pixel_label_set_text(heading, "设置房间密码");
        make_label(page_root, "设置 6 位数字密码", 12, 66, 216, 20, UI_TEXT);
        make_label(page_root, "朋友进房时需输入此密码", 12, 88, 216, 20, UI_TEXT_DIM);
        break;
    case CodeMode::ChangePwd:
        ui_pixel_label_set_text(heading, "修改房间密码");
        make_label(page_root, "输入 6 位新密码", 12, 66, 216, 20, UI_TEXT);
        make_label(page_root, "或选下方「取消密码」恢复免密", 12, 88, 216, 20, UI_TEXT_DIM);
        break;
    }
    for (int i = 0; i < 6; ++i) {
        auto *slot = make_card(page_root, 12 + i * 36, 120, 30, 38);
        auto *label = make_label(slot, "0", 0, 7, 30, 24, UI_TEXT, &ui_font_20,
                                 LV_TEXT_ALIGN_CENTER);
        s_code_slots[i] = label;
    }
    s_code_done_card = make_card(page_root, 12, 172, 216, 32);
    make_label(s_code_done_card, mode == CodeMode::Join ? "✓ 进入房间" : "✓ 完成",
               0, 6, 216, 20, UI_ACCENT, &buddy_font_16, LV_TEXT_ALIGN_CENTER);
    if (mode == CodeMode::ChangePwd) {
        s_code_clear_card = make_card(page_root, 12, 212, 216, 32);
        make_label(s_code_clear_card, "取消密码（恢复免密）", 0, 6, 216, 20, UI_AMBER,
                   &buddy_font_16, LV_TEXT_ALIGN_CENTER);
    }
    code_draw_digits();
}

// 房间页（PTT）
void show_room() {
    s_page = Page::Room;
    s_ptt_simulated = false;
    s_up_release_ticks = 0;
    s_mem_hold_mode = false;
    step_ptt([](IntercomPtt &p) {
        // 从菜单/成员页返回时若他人在讲（Busy），必须保留讲话者 ID 与真名。
        if (p.state() != IntercomPtt::State::Busy) {
            p.reset();
        }
        return IntercomPtt::None;
    });

    reset_page_root();
    char title[32];
    std::snprintf(title, sizeof(title), "频道 %06lu", (unsigned long)s_room_id);
    ui_pixel_label_set_text(heading, title);

    auto *card = make_card(page_root, 12, 50, 216, 54);
    char mem_line[24];
    if (s_room_members >= 0) {
        std::snprintf(mem_line, sizeof(mem_line), "%d 人在线", s_room_members);
    } else {
        std::snprintf(mem_line, sizeof(mem_line), "-- 人在线");
    }
    s_members_label = make_label(card, mem_line, 12, 5, 192, 20, UI_TEXT,
                                 &buddy_font_16, LV_TEXT_ALIGN_CENTER);
    make_label(card, "上下调音量 · 长按▼看成员", 4, 27, 208, 20, UI_TEXT_DIM,
               &buddy_font_16, LV_TEXT_ALIGN_CENTER);

    auto *status_card = make_card(page_root, 12, 114, 216, 122);
    s_status_label = make_label(status_card, "长按上键说话", 0, 14, 216, 24, UI_ACCENT,
                                &buddy_font_16, LV_TEXT_ALIGN_CENTER);
    s_hint_label = make_label(status_card, "松手收听", 0, 42, 216, 22, UI_TEXT_DIM,
                              &buddy_font_16, LV_TEXT_ALIGN_CENTER);
    wave_create(status_card, 72);
    wave_tick();

    set_footer("长按上键说话", "短按OK菜单 · 长按OK退出");
    draw_room_status();
}

IntercomPtt::State s_last_drawn_ptt = IntercomPtt::State::Idle;
char s_last_drawn_talker[9] = {};
char s_last_drawn_talker_name[intercom::kNicknameBufSize] = {};

void draw_room_status() {
    if (!s_status_label || !s_hint_label) return;
    const auto ptt = ptt_state();
    char talker[9];
    char talker_name[intercom::kNicknameBufSize];
    copy_talker_cache(talker);
    copy_talker_name(talker_name);
    s_last_drawn_ptt = ptt;
    std::memcpy(s_last_drawn_talker, talker, sizeof(s_last_drawn_talker));
    std::memcpy(s_last_drawn_talker_name, talker_name, sizeof(s_last_drawn_talker_name));

    if (!s_audio_ok) {
        ui_pixel_label_set_text(s_status_label, "音频未就绪");
        ui_pixel_label_set_text(s_hint_label, "退出重进试试");
        lv_obj_set_style_text_color(s_status_label, lv_color_hex(UI_DANGER), 0);
        return;
    }
    if (!s_net_ok) {
        ui_pixel_label_set_text(s_status_label, "网络未连接");
        ui_pixel_label_set_text(s_hint_label, "检查网络后重进");
        lv_obj_set_style_text_color(s_status_label, lv_color_hex(UI_DANGER), 0);
        return;
    }
    switch (ptt) {
    case IntercomPtt::State::Requesting:
        ui_pixel_label_set_text(s_status_label, "请求讲话…");
        ui_pixel_label_set_text(s_hint_label, "等待信道");
        lv_obj_set_style_text_color(s_status_label, lv_color_hex(UI_ACCENT), 0);
        break;
    case IntercomPtt::State::Talking:
        ui_pixel_label_set_text(s_status_label, "讲话中");
        ui_pixel_label_set_text(s_hint_label, "松手收听");
        lv_obj_set_style_text_color(s_status_label, lv_color_hex(UI_AMBER), 0);
        break;
    case IntercomPtt::State::Busy: {
        char line[48];
        if (talker_name[0] != '\0') {
            std::snprintf(line, sizeof(line), "%s 正在讲话", talker_name);
        } else {
            std::snprintf(line, sizeof(line), "对方正在讲话");
        }
        ui_pixel_label_set_text(s_status_label, line);
        ui_pixel_label_set_text(s_hint_label, "可按住上键排队");
        lv_obj_set_style_text_color(s_status_label, lv_color_hex(UI_TEXT_DIM), 0);
        break;
    }
    default:
        ui_pixel_label_set_text(s_status_label, "长按上键说话");
        ui_pixel_label_set_text(s_hint_label, "松手收听");
        lv_obj_set_style_text_color(s_status_label, lv_color_hex(UI_ACCENT), 0);
        break;
    }
}

// 房间菜单（R446：短按 OK 打开；客人 3 项 / 房主 3 项，无解散、无踢人）
void show_room_menu() {
    release_ptt();
    s_page = Page::RoomMenu;
    s_roommenu_sel = 0;
    hide_volume_overlay();
    reset_page_root();
    char title[32];
    std::snprintf(title, sizeof(title), "频道 %06lu", (unsigned long)s_room_id);
    ui_pixel_label_set_text(heading, title);
    const char *items[kMaxMenuItems] = {
        "查看成员",
        s_room_is_owner ? "修改密码" : "频道信息",
        "退出房间",
    };
    for (int i = 0; i < kMaxMenuItems; ++i) {
        auto *card = make_card(page_root, 12, 72 + i * 44, 216, 36);
        make_label(card, items[i], 12, 8, 192, 20, i == 2 ? UI_AMBER : UI_TEXT);
    }
    if (lv_obj_get_child(page_root, 0)) set_border(lv_obj_get_child(page_root, 0), UI_AMBER);
    set_footer("上下选择 · 确定进入", "长按确定返回房间");
}

// 频道信息（只读）
void show_channel_info() {
    s_page = Page::ChannelInfo;
    reset_page_root();
    ui_pixel_label_set_text(heading, "频道信息");
    auto *card = make_card(page_root, 12, 58, 216, 194);
    char id_line[24], type_line[32], pwd_line[24], mem_line[24];
    std::snprintf(id_line, sizeof(id_line), "%06lu", (unsigned long)s_room_id);
    const char *type_str = s_room_id == 666666 || s_room_id == 888888 || s_room_id == 999999
                               ? "公共频道"
                               : (s_room_is_owner ? "我的房间（房主）" : "朋友的房间");
    std::snprintf(type_line, sizeof(type_line), "%s", type_str);
    std::snprintf(pwd_line, sizeof(pwd_line), "%s", s_room_has_pwd ? "已设密码" : "无密码");
    if (s_room_members >= 0) {
        std::snprintf(mem_line, sizeof(mem_line), "%d 人在线", s_room_members);
    } else {
        std::snprintf(mem_line, sizeof(mem_line), "-- 人在线");
    }
    static constexpr const char *kKeys[4] = {"频道号", "类型", "密码", "在线"};
    const char *vals[4] = {id_line, type_line, pwd_line, mem_line};
    for (int i = 0; i < 4; ++i) {
        make_label(card, kKeys[i], 12, 14 + i * 30, 60, 20, UI_TEXT_DIM);
        make_label(card, vals[i], 74, 14 + i * 30, 130, 20, UI_TEXT, &buddy_font_16,
                   LV_TEXT_ALIGN_RIGHT);
    }
    make_label(card, "房间长期保留，不自动解散\n长按确定即可正常退出", 8, 130, 200, 52,
               UI_TEXT_DIM, &buddy_font_16, LV_TEXT_ALIGN_CENTER, LV_LABEL_LONG_WRAP);
    set_footer("", "短按或长按确定返回");
}

// 成员列表（R445：≤8 人一屏；>8 人上下翻页；讲话者高亮）
void draw_members_page() {
    reset_page_root();
    ui_pixel_label_set_text(heading, "房间成员");
    char summary[64];
    if (s_mem_loading && s_mem_count == 0) {
        std::snprintf(summary, sizeof(summary), "正在加载成员…");
    } else if (s_mem_total <= static_cast<int>(intercom::kMemberPageSize)) {
        std::snprintf(summary, sizeof(summary), "共 %d 人", s_mem_total);
    } else {
        const int page = s_mem_offset / static_cast<int>(intercom::kMemberPageSize) + 1;
        const int pages = (s_mem_total + static_cast<int>(intercom::kMemberPageSize) - 1) /
                          static_cast<int>(intercom::kMemberPageSize);
        std::snprintf(summary, sizeof(summary), "共 %d 人 · 第 %d/%d 页", s_mem_total, page, pages);
    }
    make_label(page_root, summary, 12, 54, 216, 20, UI_TEXT_DIM, &buddy_font_16,
               LV_TEXT_ALIGN_CENTER);

    char self_id[9];
    char talker[9];
    self_short_id(self_id);
    copy_talker_cache(talker);
    for (int i = 0; i < s_mem_count; ++i) {
        const auto &m = s_mem_items[i];
        const bool is_self = (std::strcmp(m.id, self_id) == 0);
        const bool is_talking = (talker[0] != '\0' && std::strcmp(m.id, talker) == 0);
        auto *row = make_card(page_root, 12, 78 + i * 23, 216, 22);
        if (is_talking) {
            set_border(row, UI_SUCCESS);
            lv_obj_set_style_bg_color(row, lv_color_hex(UI_SURFACE_ALT), 0);
        }
        char name_line[48];
        if (m.name[0] != '\0') {
            std::snprintf(name_line, sizeof(name_line), "%.27s%s", m.name, is_self ? "（我）" : "");
        } else {
            std::snprintf(name_line, sizeof(name_line), "%.8s%s", m.id, is_self ? "（我）" : "");
        }
        make_label(row, name_line, 8, 1, 146, 20, is_talking ? UI_SUCCESS : UI_TEXT);
        const char *tag = is_talking ? "● 讲话中" : (is_self ? "我" : "");
        make_label(row, tag, 150, 1, 58, 20, UI_SUCCESS, &buddy_font_16, LV_TEXT_ALIGN_RIGHT);
    }
    if (s_mem_hold_mode) {
        set_footer("松开下键返回房间", "上/下短按翻页");
    } else {
        set_footer("上/下翻页 · 确定返回", "长按确定返回房间");
    }
}

void request_members(int offset) {
    if (offset < 0) offset = 0;
    s_mem_offset = offset;
    s_mem_loading = true;
    s_pending = Pending::QueryMembers;
    char payload[12];
    std::snprintf(payload, sizeof(payload), "%d", offset);
    intercom::Send(T_QUERY_MEMBERS, s_room_id, reinterpret_cast<const uint8_t *>(payload),
                   std::strlen(payload));
    if (s_page == Page::Members) draw_members_page();
}

void open_members(bool hold_mode) {
    release_ptt();
    s_page = Page::Members;
    s_mem_hold_mode = hold_mode;
    s_down_release_ticks = 0;
    s_mem_count = 0;
    s_mem_total = s_room_members > 0 ? s_room_members : 0;
    s_mem_offset = 0;
    hide_volume_overlay();
    draw_members_page();
    request_members(0);
}

// ---- 网络动作 ----
// 清理本地在房会话（先释放 PTT 再清房号，确保 PTT_OFF 能带上原房号发出）
void reset_room_session() {
    release_ptt();
    s_room_id = 0;
    s_room_is_owner = false;
    s_room_has_pwd = false;
    s_room_members = -1;
    s_mem_hold_mode = false;
    s_mem_loading = false;
    hide_volume_overlay();
    step_ptt([](IntercomPtt &p) {
        p.reset();
        return IntercomPtt::None;
    });
    IntercomAudio::GetInstance().Reset();
    wake_from_standby();
}

// 正常退出房间（R446：设备端彻底取消解散，只离开自己，人走房留）
void leave_room() {
    const uint32_t rid = s_room_id;
    reset_room_session();
    if (rid != 0) intercom::Send(T_LEAVE, rid);
}

// 幂等请求（查询/进房/改密）发送并登记：若 UDP 单包丢失，Busy 页每 1.5s 重发，最多 3 次。
// 注意：T_CREATE 非幂等（重发会多建房占额度），不调用本函数。
void send_tracked_request(Pending pending, uint8_t type, uint32_t room_id,
                          const uint8_t *payload = nullptr, size_t len = 0) {
    s_pending = pending;
    s_req_type = type;
    s_req_room_id = room_id;
    s_req_len = (payload && len <= sizeof(s_req_payload)) ? len : 0;
    if (s_req_len > 0) std::memcpy(s_req_payload, payload, s_req_len);
    s_req_retries = 0;
    s_req_sent_ms = now_ms();
    intercom::Send(type, room_id, payload, len);
}

void enter_public() {
    show_busy("正在查询公共频道…");
    send_tracked_request(Pending::PublicList, T_QUERY_PUBLIC, 0);
}

void enter_myrooms() {
    show_busy("正在查询我的房间…");
    send_tracked_request(Pending::MyRooms, T_MY_ROOMS, 0);
}

void submit_create(const char *password) {
    s_pending = Pending::Create;
    s_room_members = -1;
    show_busy("正在创建房间…");
    intercom::Send(T_CREATE, 0, reinterpret_cast<const uint8_t *>(password),
                   std::strlen(password));
}

void submit_join() {
    char code[8];
    const size_t code_len = s_pwd.format(code);
    if (s_code_mode == CodeMode::Join) {
        std::memcpy(s_join_room_cache, code, 7);
        s_room_members = -1;
        show_busy("正在进入房间…");
        send_tracked_request(Pending::Join, T_JOIN, 0,
                             reinterpret_cast<const uint8_t *>(code), code_len);
    } else {
        char joined[16];
        std::snprintf(joined, sizeof(joined), "%s:%s", s_join_room_cache, code);
        show_busy("正在进入房间…");
        send_tracked_request(Pending::Join, T_JOIN, 0,
                             reinterpret_cast<const uint8_t *>(joined), std::strlen(joined));
    }
}

void submit_room_password(bool clear) {
    char payload[8] = {};
    const size_t len = clear ? 0 : s_pwd.format(payload);
    show_busy(clear ? "正在取消密码…" : "正在保存密码…");
    send_tracked_request(Pending::SetPassword, T_SET_PASSWORD, s_room_id,
                         reinterpret_cast<const uint8_t *>(payload), len);
}

// ---- 网络事件回调（net 任务上下文；不碰 UI，只写状态/音频）----
void on_net(uint8_t type, uint32_t /*room_id*/, const uint8_t *payload, size_t len) {
    auto &audio = intercom::IntercomAudio::GetInstance();
    NetState *n = s_net;
    if (!n) return;
    if (type == 0) {
        if (len >= 4 && std::memcmp(payload, "down", 4) == 0) {
            std::lock_guard<std::mutex> lock(n->m);
            n->down = true;
        }
        return;
    }
    switch (type) {
    case T_CREATE_OK:
    case T_JOIN_OK: {
        std::lock_guard<std::mutex> lock(n->m);
        bool owner = false, has_pwd = false;
        if (intercom::parse_join_ok(payload, len, n->room, &owner, &has_pwd)) {
            n->is_owner = owner;
            n->has_pwd = has_pwd;
            if (type == T_CREATE_OK) n->created = true;
            else n->joined = true;
        }
        break;
    }
    case T_LEAVE_OK: {
        std::lock_guard<std::mutex> lock(n->m);
        n->left = true;
        break;
    }
    case T_KICKED: {
        std::lock_guard<std::mutex> lock(n->m);
        n->kicked = true;
        const size_t take = len < sizeof(n->err_text) - 1 ? len : sizeof(n->err_text) - 1;
        std::memcpy(n->err_text, payload, take);
        n->err_text[take] = '\0';
        break;
    }
    case T_ERR: {
        std::lock_guard<std::mutex> lock(n->m);
        n->err = true;
        const size_t take = len < sizeof(n->err_text) - 1 ? len : sizeof(n->err_text) - 1;
        std::memcpy(n->err_text, payload, take);
        n->err_text[take] = '\0';
        break;
    }
    case T_PWD_OK: {
        std::lock_guard<std::mutex> lock(n->m);
        n->pwd_ok = true;
        n->pwd_has = (len >= 1 && payload[0] == '1');
        break;
    }
    case T_MEMBER_LIST: {
        int total = 0, offset = 0;
        bool owner = false;
        size_t count = 0;
        intercom::MemberEntry items[intercom::kMemberPageSize]{};
        if (intercom::parse_member_list(payload, len, &total, &offset, &owner, items,
                                        intercom::kMemberPageSize, &count)) {
            std::lock_guard<std::mutex> lock(n->m);
            n->mem_total = total;
            n->mem_offset = offset;
            n->mem_is_owner = owner;
            n->mem_count = count;
            std::memcpy(n->mem_items, items, sizeof(items));
            n->mem_ready = true;
        }
        break;
    }
    case T_PTT_GRANTED:
        note_voice_activity();
        wake_from_standby();
        execute_ptt_actions(step_ptt([](IntercomPtt &p) { return p.on_granted(); }));
        break;
    case T_PTT_BUSY: {
        note_voice_activity();
        wake_from_standby();
        char id[9], name[intercom::kNicknameBufSize];
        intercom::parse_talker_payload(payload, len, id, name);
        execute_ptt_actions(step_ptt_named(id, name, [&](IntercomPtt &p) { return p.on_busy(id); }));
        break;
    }
    case T_AUDIO:
        note_voice_activity();
        wake_from_standby();
        if (ptt_state() != IntercomPtt::State::Talking && !audio.IsRecording()) {
            audio.PushIncomingAudio(payload, len);
            audio.StartPlayback();
        }
        break;
    case T_TALK_START: {
        note_voice_activity();
        wake_from_standby();
        char id[9], name[intercom::kNicknameBufSize];
        intercom::parse_talker_payload(payload, len, id, name);
        execute_ptt_actions(
            step_ptt_named(id, name, [&](IntercomPtt &p) { return p.on_talk_start(id); }));
        break;
    }
    case T_TALK_END: {
        note_voice_activity();
        char id[9], self[9];
        payload_short_id(payload, len, id);
        self_short_id(self);
        execute_ptt_actions(step_ptt([&](IntercomPtt &p) {
            return p.on_talk_end(id, self, now_ms());
        }));
        break;
    }
    case T_MEMBERS: {
        int count = 0;
        size_t i = 0;
        for (; i < len && payload[i] >= '0' && payload[i] <= '9'; ++i)
            count = count * 10 + (payload[i] - '0');
        char id[9] = {}, name[intercom::kNicknameBufSize] = {};
        if (i < len && payload[i] == ',') {
            ++i;
            intercom::parse_talker_payload(payload + i, len - i, id, name);
        }
        {
            std::lock_guard<std::mutex> lock(n->m);
            n->members = count;
        }
        execute_ptt_actions(step_ptt_named(id, name, [&](IntercomPtt &p) {
            return p.on_members_talker(id, now_ms());
        }));
        break;
    }
    case T_PUBLIC_LIST: {
        std::lock_guard<std::mutex> lock(n->m);
        const size_t take = len < sizeof(n->public_list) - 1 ? len : sizeof(n->public_list) - 1;
        std::memcpy(n->public_list, payload, take);
        n->public_list[take] = '\0';
        n->public_ready = true;
        break;
    }
    case T_MY_ROOMS_LIST: {
        std::lock_guard<std::mutex> lock(n->m);
        const size_t take = len < sizeof(n->my_rooms) - 1 ? len : sizeof(n->my_rooms) - 1;
        std::memcpy(n->my_rooms, payload, take);
        n->my_rooms[take] = '\0';
        n->myrooms_ready = true;
        break;
    }
    default:
        break;
    }
}

void code_move_focus(int dir);

// ---- UI tick（100ms）：消费网络状态 ----
void ui_tick(lv_timer_t *) {
    if (!s_running || !s_net) return;
    if (!app_registry_screen_is_on()) return;

    bool joined = false, created = false, left = false, kicked = false, err = false;
    bool public_ready = false, myrooms_ready = false, pwd_ok = false, pwd_has = false;
    bool mem_ready = false, down = false;
    int members = -1;
    char room[8] = {}, err_text[64] = {};
    char public_list[96] = {}, my_rooms[96] = {};
    NetState snapshot{};
    {
        std::lock_guard<std::mutex> lock(s_net->m);
        joined = s_net->joined; s_net->joined = false;
        created = s_net->created; s_net->created = false;
        left = s_net->left; s_net->left = false;
        kicked = s_net->kicked; s_net->kicked = false;
        err = s_net->err; s_net->err = false;
        public_ready = s_net->public_ready; s_net->public_ready = false;
        myrooms_ready = s_net->myrooms_ready; s_net->myrooms_ready = false;
        pwd_ok = s_net->pwd_ok; s_net->pwd_ok = false;
        pwd_has = s_net->pwd_has;
        mem_ready = s_net->mem_ready; s_net->mem_ready = false;
        down = s_net->down; s_net->down = false;
        members = s_net->members; s_net->members = -1;
        std::memcpy(room, s_net->room, sizeof(room));
        std::memcpy(err_text, s_net->err_text, sizeof(err_text));
        std::memcpy(public_list, s_net->public_list, sizeof(public_list));
        std::memcpy(my_rooms, s_net->my_rooms, sizeof(my_rooms));
        snapshot.is_owner = s_net->is_owner;
        snapshot.has_pwd = s_net->has_pwd;
        snapshot.mem_total = s_net->mem_total;
        snapshot.mem_offset = s_net->mem_offset;
        snapshot.mem_is_owner = s_net->mem_is_owner;
        snapshot.mem_count = s_net->mem_count;
        std::memcpy(snapshot.mem_items, s_net->mem_items, sizeof(snapshot.mem_items));
    }

    if (!bsp_lvgl_lock(50)) return;

    // 输码页长按上下持续按住时连移输入格（松手或切页即停）
    if (s_page == Page::Code && s_code_hold_dir != 0 &&
        esp_timer_get_time() >= s_code_hold_next_us) {
        code_move_focus(s_code_hold_dir);
    }

    static int tick_count = 0;
    if ((++tick_count % 10) == 0) refresh();

    if (down) {
        s_net_ok = false;
        wake_from_standby();
        execute_ptt_actions(step_ptt([](IntercomPtt &p) {
            const uint8_t a = p.release();
            p.reset();
            return static_cast<uint8_t>(a & ~IntercomPtt::SendPttOff);
        }));
        if (s_page == Page::Room) draw_room_status();
    }

    if ((joined || created) &&
        (s_pending == Pending::Join || s_pending == Pending::Create)) {
        s_room_id = 0;
        for (int i = 0; i < 6 && room[i] >= '0' && room[i] <= '9'; ++i)
            s_room_id = s_room_id * 10 + (room[i] - '0');
        s_room_is_owner = snapshot.is_owner;
        s_room_has_pwd = snapshot.has_pwd;
        if (created) s_room_is_owner = true;
        s_pending = Pending::None;
        home_profile_t prof{};
        home_profile_get(&prof);
        intercom::SetSelfName(prof.name);
        intercom::SendSelfName();
        ESP_LOGI(kTag, "Joined room %06lu as '%s' owner=%d pwd=%d",
                 (unsigned long)s_room_id, intercom::GetSelfName(),
                 (int)s_room_is_owner, (int)s_room_has_pwd);
        show_room();
    }
    if (left) {
        if (s_page == Page::Room || s_page == Page::RoomMenu || s_page == Page::Members ||
            s_page == Page::ChannelInfo || s_page == Page::Busy || s_room_id != 0) {
            s_room_id = 0;
            show_menu();
            bsp_lvgl_unlock();
            return;
        }
    }
    if (kicked) {
        reset_room_session();
        show_busy(err_text[0] ? err_text : "已被移出房间");
        s_pending = Pending::None;
        bsp_lvgl_unlock();
        return;
    }
    if (err) {
        const Pending failed = s_pending;
        s_pending = Pending::None;
        if (failed == Pending::Join && std::strstr(err_text, "密码") != nullptr &&
            s_join_room_cache[0] != '\0') {
            show_code(CodeMode::JoinPwd);
            bsp_lvgl_unlock();
            return;
        }
        if (failed == Pending::Create && s_page == Page::Busy) {
            // 建房失败（如满 2 个额度）：回建房方式页并提示原因
            show_create_menu();
            if (lv_obj_get_child(page_root, 0)) {
                make_label(page_root, err_text, 12, 200, 216, 40, UI_DANGER, &buddy_font_16,
                           LV_TEXT_ALIGN_CENTER, LV_LABEL_LONG_WRAP);
            }
            bsp_lvgl_unlock();
            return;
        }
        if (failed == Pending::SetPassword) {
            show_room();
            if (s_hint_label) {
                ui_pixel_label_set_text(s_hint_label, err_text[0] ? err_text : "修改失败");
                lv_obj_set_style_text_color(s_hint_label, lv_color_hex(UI_DANGER), 0);
            }
            bsp_lvgl_unlock();
            return;
        }
        if (failed == Pending::QueryMembers && s_page == Page::Members) {
            s_mem_loading = false;
            draw_members_page();
            bsp_lvgl_unlock();
            return;
        }
        if (s_page == Page::Busy) {
            show_busy(err_text[0] ? err_text : "请求失败");
            bsp_lvgl_unlock();
            return;
        }
    }
    if (pwd_ok) {
        s_room_has_pwd = pwd_has;
        for (size_t i = 0; i < s_my_count; ++i) {
            uint32_t rid = 0;
            for (int k = 0; k < 6; ++k) rid = rid * 10 + (s_my_rooms[i].id[k] - '0');
            if (rid == s_room_id) s_my_rooms[i].has_pwd = pwd_has;
        }
        ESP_LOGI(kTag, "Room %06lu password %s", (unsigned long)s_room_id,
                 pwd_has ? "set" : "cleared");
        show_room();
        if (s_hint_label) {
            ui_pixel_label_set_text(s_hint_label, pwd_has ? "密码已保存" : "已取消密码");
            lv_obj_set_style_text_color(s_hint_label, lv_color_hex(UI_SUCCESS), 0);
        }
        bsp_lvgl_unlock();
        return;
    }
    if (mem_ready) {
        s_mem_total = snapshot.mem_total;
        s_mem_offset = snapshot.mem_offset;
        std::memcpy(s_mem_items, snapshot.mem_items, sizeof(s_mem_items));
        s_mem_count = static_cast<int>(snapshot.mem_count);
        s_mem_loading = false;
        s_room_is_owner = snapshot.mem_is_owner;
        if (s_room_members < 0) s_room_members = s_mem_total;
        if (s_page == Page::Members) draw_members_page();
    }
    if (public_ready) {
        // 公共房无人数密码字段，复用 parse_room_list 后转换
        intercom::RoomEntry entries[kMaxPublicRooms]{};
        s_public_count = intercom::parse_room_list(public_list, entries, kMaxPublicRooms);
        for (size_t i = 0; i < s_public_count; ++i) {
            std::memcpy(s_public_rooms[i].id, entries[i].id, 8);
            s_public_rooms[i].members = entries[i].members;
        }
        if (s_pending == Pending::PublicList) {
            s_pending = Pending::None;
            show_public();
            bsp_lvgl_unlock();
            return;
        }
    }
    if (myrooms_ready) {
        s_my_count = intercom::parse_room_list(my_rooms, s_my_rooms, kMaxMyRooms);
        if (s_pending == Pending::MyRooms) {
            s_pending = Pending::None;
            show_myrooms();
            bsp_lvgl_unlock();
            return;
        }
    }
    if (members >= 0) {
        s_room_members = members;
        if (s_members_label) {
            char line[32];
            std::snprintf(line, sizeof(line), "%d 人在线", members);
            ui_pixel_label_set_text(s_members_label, line);
        }
    }
    bsp_lvgl_unlock();
}

// ---- 发送与对账循环（30ms，LVGL 定时器上下文，已持 LVGL 锁）----
void audio_tx_tick(lv_timer_t *) {
    auto &audio = intercom::IntercomAudio::GetInstance();
    const auto st = ptt_state();
    const int64_t now_us = esp_timer_get_time();

    // 音量浮层 1.5s 自动消失
    if (s_vol_card && s_vol_hide_at_us > 0 && now_us >= s_vol_hide_at_us) {
        hide_volume_overlay();
    }

    // 幂等请求丢包重发：1.5s 无响应重发，最多 3 次；仍无响应则提示超时，不再无限卡「正在查询…」
    if (s_page == Page::Busy && s_pending != Pending::None &&
        s_pending != Pending::Create && s_pending != Pending::NetFail &&
        static_cast<uint32_t>(now_ms() - s_req_sent_ms) >= 1500) {
        if (s_req_retries < 3) {
            ++s_req_retries;
            s_req_sent_ms = now_ms();
            ESP_LOGW(kTag, "Retry req pending=%d (%d/3)", static_cast<int>(s_pending), s_req_retries);
            intercom::Send(s_req_type, s_req_room_id, s_req_payload, s_req_len);
        } else {
            ESP_LOGW(kTag, "Req timeout pending=%d after %d retries",
                     static_cast<int>(s_pending), s_req_retries);
            s_pending = Pending::None;
            show_busy("网络超时，请返回重试");
        }
    }

    // 长按下键看成员：松开下键即回（物理 ADC 对账兜底，防松手事件被锁吞掉）
    if (s_page == Page::Members && s_mem_hold_mode) {
        const int mv = bsp_button_read_mv();
        if (mv >= kDownKeyMaxMv) {
            if (++s_down_release_ticks >= 3) {
                s_down_release_ticks = 0;
                show_room();
            }
        } else if (mv >= 0) {
            s_down_release_ticks = 0;
        }
    }

    if (s_page == Page::Room) {
        char talker[9], talker_name[intercom::kNicknameBufSize];
        copy_talker_cache(talker);
        copy_talker_name(talker_name);
        if (st != s_last_drawn_ptt || std::strcmp(talker, s_last_drawn_talker) != 0 ||
            std::strcmp(talker_name, s_last_drawn_talker_name) != 0) {
            draw_room_status();
        }
        wave_tick();
        bool up_held = true;
        if (!s_ptt_simulated &&
            (st == IntercomPtt::State::Requesting || st == IntercomPtt::State::Talking)) {
            const int mv = bsp_button_read_mv();
            if (mv >= 0) {
                if (mv >= kUpKeyMaxMv) {
                    if (++s_up_release_ticks >= 4) up_held = false;
                } else {
                    s_up_release_ticks = 0;
                }
            }
        } else {
            s_up_release_ticks = 0;
        }
        execute_ptt_actions(step_ptt([&](IntercomPtt &p) { return p.tick(now_ms(), up_held); }));
    }

    if (ptt_state() != IntercomPtt::State::Talking || s_room_id == 0) return;
    uint8_t frame[intercom::kOpusFrameMaxBytes];
    while (audio.HasPendingEncoded()) {
        size_t len = 0;
        if (audio.PopEncodedFrame(frame, sizeof(frame), &len) && len > 0) {
            intercom::Send(T_AUDIO, s_room_id, frame, len);
        }
    }
}

// ---- 按键 ----
void menu_key(uint8_t btn, app_btn_event_t event) {
    if (event != BTN_EVT_CLICK) return;
    if (btn == BSP_BTN_DOWN) {
        s_menu_sel = (s_menu_sel + 1) % kMaxMenuItems;
    } else if (btn == BSP_BTN_UP) {
        s_menu_sel = (s_menu_sel + kMaxMenuItems - 1) % kMaxMenuItems;
    } else if (btn == BSP_BTN_OK) {
        switch (s_menu_sel) {
        case 0: enter_public(); return;
        case 1: enter_myrooms(); return;
        case 2: show_code(CodeMode::Join); return;
        }
    }
    for (int i = 0; i < kMaxMenuItems; ++i) {
        lv_obj_t *card = lv_obj_get_child(page_root, i);
        if (card) set_border(card, i == s_menu_sel ? UI_AMBER : UI_BORDER);
    }
}

void list_key(uint8_t btn, app_btn_event_t event, size_t count) {
    if (event != BTN_EVT_CLICK || count == 0) return;
    if (btn == BSP_BTN_DOWN) {
        s_list_sel = static_cast<int>((s_list_sel + 1) % count);
    } else if (btn == BSP_BTN_UP) {
        s_list_sel = static_cast<int>((s_list_sel + static_cast<int>(count) - 1) % count);
    } else if (btn == BSP_BTN_OK) {
        if (s_page == Page::Public) {
            if (s_list_sel >= 0 && s_list_sel < static_cast<int>(s_public_count)) {
                char payload[8];
                std::snprintf(payload, sizeof(payload), "%s", s_public_rooms[s_list_sel].id);
                std::memcpy(s_join_room_cache, payload, sizeof(s_join_room_cache));
                s_room_members = -1;
                show_busy("正在进入频道…");
                send_tracked_request(Pending::Join, T_JOIN, 0,
                                     reinterpret_cast<const uint8_t *>(payload), std::strlen(payload));
                return;
            }
        } else if (s_page == Page::MyRooms) {
            if (s_list_sel == 0) {
                show_create_menu();
                return;
            }
            const int idx = s_list_sel - 1;
            if (idx >= 0 && idx < static_cast<int>(s_my_count)) {
                char payload[8];
                std::snprintf(payload, sizeof(payload), "%s", s_my_rooms[idx].id);
                std::memcpy(s_join_room_cache, payload, sizeof(s_join_room_cache));
                s_room_members = -1;
                show_busy("正在进入房间…");
                send_tracked_request(Pending::Join, T_JOIN, 0,
                                     reinterpret_cast<const uint8_t *>(payload), std::strlen(payload));
                return;
            }
        }
    }
    for (size_t i = 0; i < count; ++i) {
        lv_obj_t *card = lv_obj_get_child(page_root, static_cast<uint32_t>(i));
        if (card) set_border(card, static_cast<int>(i) == s_list_sel ? UI_AMBER : UI_BORDER);
    }
}

void create_menu_key(uint8_t btn, app_btn_event_t event) {
    if (event != BTN_EVT_CLICK) return;
    if (btn == BSP_BTN_DOWN || btn == BSP_BTN_UP) {
        s_createmenu_sel = 1 - s_createmenu_sel;
    } else if (btn == BSP_BTN_OK) {
        if (s_createmenu_sel == 0) {
            submit_create("");
        } else {
            show_code(CodeMode::CreatePwd);
        }
        return;
    }
    for (int i = 0; i < 2; ++i) {
        lv_obj_t *card = lv_obj_get_child(page_root, i);
        if (card) set_border(card, i == s_createmenu_sel ? UI_AMBER : UI_BORDER);
    }
}

void code_move_focus(int dir) {
    const int max_focus = (s_code_mode == CodeMode::ChangePwd) ? 7 : 6;
    int next = s_code_focus + dir;
    if (next < 0) next = 0;
    if (next > max_focus) next = max_focus;
    // 到边界停住不循环：防止长按上键越过第 1 格直接跳到「✓ 完成」导致误提交
    if (next == s_code_focus) {
        s_code_hold_dir = 0;
        return;
    }
    s_code_focus = next;
    s_code_hold_next_us = esp_timer_get_time() + 200 * 1000;
    code_draw_digits();
}

void code_key(uint8_t btn, app_btn_event_t event) {
    if (btn == BSP_BTN_UP || btn == BSP_BTN_DOWN) {
        if (event == BTN_EVT_LONG_UP || event == BTN_EVT_RELEASE) {
            s_code_hold_dir = 0;
            return;
        }
        if (event == BTN_EVT_LONG) {
            // 长按上键回上一输入格、长按下键到下一输入格；按住不放由 ui_tick 每 200ms 连移
            s_code_hold_dir = (btn == BSP_BTN_UP) ? -1 : 1;
            code_move_focus(s_code_hold_dir);
            return;
        }
    }
    if (event != BTN_EVT_CLICK) return;
    const int max_focus = (s_code_mode == CodeMode::ChangePwd) ? 7 : 6;
    if (btn == BSP_BTN_UP) {
        if (s_code_focus <= 5) {
            s_pwd.increment(s_code_focus);
        } else {
            s_code_focus = (s_code_focus + max_focus) % (max_focus + 1);
        }
    } else if (btn == BSP_BTN_DOWN) {
        if (s_code_focus <= 5) {
            s_pwd.decrement(s_code_focus);
        } else {
            s_code_focus = (s_code_focus + 1) % (max_focus + 1);
        }
    } else if (btn == BSP_BTN_OK) {
        if (s_code_focus <= 5) {
            if (s_code_mode == CodeMode::Join && s_code_focus == 5) {
                submit_join();
                return;
            }
            ++s_code_focus;
        } else if (s_code_focus == 6) {
            if (s_code_mode == CodeMode::Join || s_code_mode == CodeMode::JoinPwd) {
                submit_join();
                return;
            }
            if (s_code_mode == CodeMode::CreatePwd) {
                char pwd[8];
                s_pwd.format(pwd);
                submit_create(pwd);
                return;
            }
            if (s_code_mode == CodeMode::ChangePwd) {
                submit_room_password(false);
                return;
            }
        } else if (s_code_focus == 7 && s_code_mode == CodeMode::ChangePwd) {
            submit_room_password(true);
            return;
        }
    }
    code_draw_digits();
}

void room_key(uint8_t btn, app_btn_event_t event, uint16_t mv) {
    if (btn == BSP_BTN_OK) {
        // 短按 OK = 打开房间菜单；长按 OK 由 registry → back() 正常退出房间
        if (event == BTN_EVT_CLICK) {
            show_room_menu();
        }
    } else if (btn == BSP_BTN_UP) {
        if (event == BTN_EVT_CLICK) {
            adjust_volume(+10);
        } else if (event == BTN_EVT_LONG) {
            hide_volume_overlay();
            if (!s_audio_ok || !s_net_ok) {
                draw_room_status();
                return;
            }
            note_voice_activity();
            s_ptt_simulated = (mv == 0xFFFF);
            s_up_release_ticks = 0;
            execute_ptt_actions(step_ptt([&](IntercomPtt &p) { return p.press(now_ms()); }));
        } else if (event == BTN_EVT_LONG_UP || event == BTN_EVT_RELEASE) {
            s_ptt_simulated = false;
            s_up_release_ticks = 0;
            execute_ptt_actions(step_ptt([](IntercomPtt &p) { return p.release(); }));
        }
    } else if (btn == BSP_BTN_DOWN) {
        if (event == BTN_EVT_CLICK) {
            adjust_volume(-10);
        } else if (event == BTN_EVT_LONG) {
            open_members(true);
        } else if (event == BTN_EVT_LONG_UP || event == BTN_EVT_RELEASE) {
            if (s_page == Page::Members && s_mem_hold_mode) {
                s_down_release_ticks = 0;
                show_room();
            }
        }
    }
}

void room_menu_key(uint8_t btn, app_btn_event_t event) {
    if (event != BTN_EVT_CLICK) return;
    if (btn == BSP_BTN_DOWN) {
        s_roommenu_sel = (s_roommenu_sel + 1) % kMaxMenuItems;
    } else if (btn == BSP_BTN_UP) {
        s_roommenu_sel = (s_roommenu_sel + kMaxMenuItems - 1) % kMaxMenuItems;
    } else if (btn == BSP_BTN_OK) {
        switch (s_roommenu_sel) {
        case 0:
            open_members(false);
            return;
        case 1:
            if (s_room_is_owner) show_code(CodeMode::ChangePwd);
            else show_channel_info();
            return;
        case 2:
            leave_room();
            show_menu();
            return;
        }
    }
    for (int i = 0; i < kMaxMenuItems; ++i) {
        lv_obj_t *card = lv_obj_get_child(page_root, i);
        if (card) set_border(card, i == s_roommenu_sel ? UI_AMBER : UI_BORDER);
    }
}

void members_key(uint8_t btn, app_btn_event_t event) {
    if (btn == BSP_BTN_DOWN && (event == BTN_EVT_LONG_UP || event == BTN_EVT_RELEASE)) {
        if (s_mem_hold_mode) {
            s_down_release_ticks = 0;
            show_room();
        }
        return;
    }
    if (event != BTN_EVT_CLICK) return;
    if (btn == BSP_BTN_UP) {
        if (s_mem_offset > 0) {
            request_members(s_mem_offset - static_cast<int>(intercom::kMemberPageSize));
        }
    } else if (btn == BSP_BTN_DOWN) {
        if (s_mem_offset + static_cast<int>(intercom::kMemberPageSize) < s_mem_total) {
            request_members(s_mem_offset + static_cast<int>(intercom::kMemberPageSize));
        }
    } else if (btn == BSP_BTN_OK) {
        show_room();
    }
}

void key(uint8_t btn, app_btn_event_t event, uint16_t mv) {
    // 松手事件优先级最高：即使 LVGL 锁忙也不能丢
    if ((btn == BSP_BTN_UP || btn == BSP_BTN_DOWN) &&
        (event == BTN_EVT_LONG_UP || event == BTN_EVT_RELEASE)) {
        s_code_hold_dir = 0;
    }
    if (btn == BSP_BTN_UP && (event == BTN_EVT_LONG_UP || event == BTN_EVT_RELEASE) &&
        s_running && s_page == Page::Room) {
        s_ptt_simulated = false;
        s_up_release_ticks = 0;
        execute_ptt_actions(step_ptt([](IntercomPtt &p) { return p.release(); }));
    }
    if (btn == BSP_BTN_DOWN && (event == BTN_EVT_LONG_UP || event == BTN_EVT_RELEASE) &&
        s_running && s_page == Page::Members && s_mem_hold_mode) {
        if (bsp_lvgl_lock(500)) {
            s_down_release_ticks = 0;
            show_room();
            bsp_lvgl_unlock();
        }
        return;
    }
    if (!bsp_lvgl_lock(500)) {
        ESP_LOGW(kTag, "key: lvgl lock busy, dropped");
        return;
    }
    switch (s_page) {
    case Page::Menu:
        menu_key(btn, event);
        break;
    case Page::Public:
        list_key(btn, event, s_public_count);
        break;
    case Page::MyRooms:
        list_key(btn, event, s_my_count + 1);
        break;
    case Page::CreateMenu:
        create_menu_key(btn, event);
        break;
    case Page::Code:
        code_key(btn, event);
        break;
    case Page::Room:
        room_key(btn, event, mv);
        break;
    case Page::RoomMenu:
        room_menu_key(btn, event);
        break;
    case Page::ChannelInfo:
        if (event == BTN_EVT_CLICK && btn == BSP_BTN_OK) show_room();
        break;
    case Page::Members:
        members_key(btn, event);
        break;
    case Page::Busy:
        break;
    }
    bsp_lvgl_unlock();
}

bool back() {
    if (!bsp_lvgl_lock(500)) return true;
    bool handled = true;
    switch (s_page) {
    case Page::Menu:
        handled = false;  // 顶层：退出 app
        break;
    case Page::Room: {
        // 长按 OK = 正常退出房间（不解散）
        leave_room();
        show_menu();
        break;
    }
    case Page::RoomMenu:
    case Page::Members:
    case Page::ChannelInfo:
        show_room();
        break;
    case Page::CreateMenu:
        show_myrooms();
        break;
    case Page::Code:
        if (s_code_mode == CodeMode::JoinPwd) {
            show_code(CodeMode::Join);
        } else if (s_code_mode == CodeMode::CreatePwd) {
            show_create_menu();
        } else if (s_code_mode == CodeMode::ChangePwd) {
            show_room_menu();
        } else {
            show_menu();
        }
        break;
    case Page::Busy:
        if (s_pending == Pending::NetFail) {
            handled = false;
        } else if (s_room_id != 0) {
            s_pending = Pending::None;
            show_room();
        } else {
            show_menu();
        }
        break;
    default:
        show_menu();
        break;
    }
    bsp_lvgl_unlock();
    return handled;
}

bool ptt_active() {
    return s_running && s_page == Page::Room;
}

void refresh() {
    if (!screen) return;
    ui_pixel_battery_set(&battery, bsp_battery_soc());
    ui_status_wifi_refresh(wifi_bars);
}

// ---- 生命周期 ----
void start() {
    if (!bsp_lvgl_lock(1000)) return;
    s_running = true;
    s_page = Page::Menu;
    s_room_id = 0;
    s_room_is_owner = false;
    s_room_has_pwd = false;
    s_ptt_simulated = false;
    s_up_release_ticks = 0;
    s_down_release_ticks = 0;
    s_mem_hold_mode = false;
    s_mem_loading = false;
    s_code_hold_dir = 0;
    s_vol_hide_at_us = 0;
    step_ptt([](IntercomPtt &p) {
        p.reset();
        return IntercomPtt::None;
    });

    s_pending = Pending::None;
    s_public_count = 0;
    s_my_count = 0;
    s_join_room_cache[0] = '\0';
    s_talker_cache[0] = '\0';
    s_talker_name[0] = '\0';
    s_last_drawn_talker_name[0] = '\0';
    s_net = new NetState();

    home_profile_t prof{};
    home_profile_get(&prof);
    intercom::SetSelfName(prof.name);
    ESP_LOGI(kTag, "Self display name='%s'", intercom::GetSelfName());

    screen = lv_obj_create(nullptr);
    ui_pixel_background(screen);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);

    auto *top = ui_pixel_top_bar(screen);
    ui_pixel_wifi_bars_create(top, UI_STATUS_WIFI_X, 18, wifi_bars);
    auto *name = ui_pixel_label(top, "对讲机", &buddy_font_16, UI_TEXT);
    lv_obj_align(name, LV_ALIGN_LEFT_MID, 42, 0);
    battery = ui_pixel_battery_create(top, UI_STATUS_BATTERY_X, 6, UI_TEXT, &lv_font_montserrat_14);

    heading = make_label(screen, "", 12, 34, 216, 20, UI_ACCENT);
    footer_primary = ui_pixel_footer(screen, "", "", &buddy_font_16);
    footer_secondary = lv_obj_get_child(screen, lv_obj_get_index(footer_primary) + 1);

    // 音量浮层（y=228, h=38 → 底 266 < footer 272；默认隐藏，置于最顶层）
    s_volume = settings_get_volume();
    s_vol_card = make_card(screen, 22, 228, 196, 38, 6);
    lv_obj_set_style_border_color(s_vol_card, lv_color_hex(UI_AMBER), 0);
    s_vol_label = make_label(s_vol_card, "音量", 8, 2, 180, 20, UI_TEXT, &buddy_font_16,
                             LV_TEXT_ALIGN_CENTER);
    auto *bar_bg = make_card(s_vol_card, 12, 25, 172, 6, 3);
    lv_obj_set_style_border_width(bar_bg, 0, 0);
    s_vol_fill = make_card(bar_bg, 0, 0, 120, 6, 3);
    lv_obj_set_style_border_width(s_vol_fill, 0, 0);
    lv_obj_set_style_bg_color(s_vol_fill, lv_color_hex(UI_ACCENT), 0);
    lv_obj_add_flag(s_vol_card, LV_OBJ_FLAG_HIDDEN);

    lv_screen_load(screen);

    s_audio_ok = IntercomAudio::GetInstance().Init() == ESP_OK;

    intercom::SetEventHandler(on_net);
    s_net_ok = intercom::NetInit();
    if (s_net_ok) {
        xTaskCreate(intercom::NetTask, "icm-net", 5 * 1024, nullptr, 5, nullptr);
    }

    ui_timer = lv_timer_create(ui_tick, 100, nullptr);
    tx_timer = lv_timer_create(audio_tx_tick, 30, nullptr);

    if (s_net_ok) {
        show_menu();
    } else {
        s_pending = Pending::NetFail;
        show_busy("网络连接失败\n请检查网络后重进");
    }
    bsp_lvgl_unlock();
}

bool prepare_stop() {
    execute_ptt_actions(step_ptt([](IntercomPtt &p) {
        const uint8_t a = p.release();
        p.reset();
        return a;
    }));
    intercom::NetDeinit();
    wake_from_standby();  // 退出前恢复 Wi-Fi BALANCED，避免 LOW_POWER 泄漏给其他应用
    IntercomAudio::RequestStop();
    IntercomAudio::GetInstance().AbortPlayback();
    return !IntercomAudio::GetInstance().IsPlaying() &&
           !IntercomAudio::GetInstance().IsRecording();
}

void stop() {
    s_running = false;
    wake_from_standby();
    s_code_hold_dir = 0;
    s_codec_standby.store(false, std::memory_order_release);
    s_last_voice_us.store(0, std::memory_order_release);
    step_ptt([](IntercomPtt &p) {
        p.reset();
        return IntercomPtt::None;
    });

    intercom::SetEventHandler(nullptr);
    intercom::NetDeinit();
    IntercomAudio::GetInstance().Deinit();

    if (!bsp_lvgl_lock(1000)) return;
    if (ui_timer) {
        lv_timer_delete(ui_timer);
        ui_timer = nullptr;
    }
    if (tx_timer) {
        lv_timer_delete(tx_timer);
        tx_timer = nullptr;
    }
    if (screen) {
        lv_obj_delete(screen);
        screen = nullptr;
    }
    heading = nullptr;
    page_root = nullptr;
    footer_primary = footer_secondary = nullptr;
    s_members_label = s_status_label = s_hint_label = nullptr;
    s_vol_card = s_vol_label = s_vol_fill = nullptr;
    s_code_done_card = s_code_clear_card = nullptr;
    for (auto *&bar : wifi_bars) bar = nullptr;
    for (auto *&slot : s_code_slots) slot = nullptr;
    for (auto *&bar : s_wave_bars) bar = nullptr;
    battery = {};
    delete s_net;
    s_net = nullptr;
    bsp_lvgl_unlock();

    ESP_LOGI(kTag, "App stopped. free=%u largest=%u",
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
}

} // namespace

void power_tick(int64_t now_us, int64_t last_activity_us) {
    if (!s_running.load(std::memory_order_acquire)) return;
    // 房内所有子页（房间页/房间菜单/成员页/频道信息/改密页）统一算在房
    const bool in_room = (s_room_id != 0);
    const int64_t key_idle_sec = last_activity_us > 0 ? (now_us - last_activity_us) / 1000000LL : 0;
    if (!in_room) {
        wake_from_standby();
        if (night_sleep::intercom_menu_exit_due(false, key_idle_sec) &&
            !app_registry_switch_pending()) {
            ESP_LOGI(kTag, "Intercom menu idle %llds: back to home to free audio",
                     static_cast<long long>(key_idle_sec));
            app_registry_switch_to(APP_ID_HOME);
        }
        return;
    }

    auto &audio = IntercomAudio::GetInstance();
    const bool ptt_or_playing = ptt_state() != IntercomPtt::State::Idle ||
                                audio.IsRecording() || audio.IsPlaying();
    if (ptt_or_playing) {
        s_last_voice_us.store(now_us, std::memory_order_release);
    }
    const int64_t voice_at = s_last_voice_us.load(std::memory_order_acquire);
    const int64_t voice_idle_sec = voice_at > 0 ? (now_us - voice_at) / 1000000LL : key_idle_sec;
    const int64_t room_idle_sec = key_idle_sec < voice_idle_sec ? key_idle_sec : voice_idle_sec;

    switch (night_sleep::intercom_step(room_idle_sec, voice_idle_sec, ptt_or_playing)) {
    case night_sleep::IntercomStep::Leave:
        if (app_registry_switch_pending()) return;
        ESP_LOGW(kTag, "Intercom room idle %llds (>=2h): auto leave and back to home",
                 static_cast<long long>(room_idle_sec));
        leave_room();
        app_registry_switch_to(APP_ID_HOME);
        break;
    case night_sleep::IntercomStep::Standby:
        set_intercom_standby(true);
        break;
    case night_sleep::IntercomStep::Active:
        wake_from_standby();
        break;
    }
}

} // namespace intercom_app

extern const passport_app_t g_intercom_app;
const passport_app_t g_intercom_app = {
    .id = APP_ID_INTERCOM, .name = "对讲机", .en_name = "INTERCOM",
    .desc = "公网对讲 · 聊天室", .tag = "网络", .theme_color = 0x2F6BFF,
    .init = nullptr, .start = intercom_app::start, .stop = intercom_app::stop,
    .on_key = intercom_app::key,
    .prepare_stop = intercom_app::prepare_stop, .on_back = intercom_app::back,
    .ptt_active = intercom_app::ptt_active,
};
