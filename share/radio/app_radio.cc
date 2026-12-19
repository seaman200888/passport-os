#include "apps/radio/app_radio.h"
#include "apps/radio/radio_ui.h"
#include "apps/radio/radio_player.h"
#include "apps/radio/radio_catalog.h"
#include "apps/radio/radio_library.h"
#include "apps/radio/radio_presets.h"
#include "apps/home/home_profile.h"
#include "voice_intent.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "wifi_manager.h"
#include "ssid_manager.h"
#include "bsp_display.h"
#include "bsp_button.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include <atomic>
#include <algorithm>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <new>

static const char *TAG = "app_radio";

namespace {

std::atomic<bool> s_radio_active{false};
std::atomic<bool> s_wifi_connected{false};
std::atomic<bool> s_ui_alive{false};
std::atomic<bool> s_player_ready{false};
// Reserve before task creation so concurrent Wi-Fi/start paths own one worker.
std::atomic<bool> s_catalog_running{false};
std::atomic<bool> s_catalog_cancel{false};
// One successful city search per Radio session. Outdoor Wi-Fi drops and
// returns often; re-running the search on every reconnect stopped playback
// for several seconds each time.
std::atomic<bool> s_catalog_installed{false};
SemaphoreHandle_t s_catalog_commit = nullptr;
// Xiaozhi voice request for this session (heap; the catalog worker takes it).
std::atomic<voice_intent::Request *> s_voice{nullptr};
// Voice "stop after N minutes": pauses (never powers off, unlike the settings
// sleep timer). The task waits for app stop after firing, so its handle stays
// valid for the notification that ends it.
TaskHandle_t s_stop_task = nullptr;
std::atomic<bool> s_stop_running{false};

// R451/R453: UP/DOWN double-click disambiguation (450 ms). Only touched on
// the input task (and reset on session start/stop). Single clicks tune with
// zero delay; a second click of the same key within 450 ms reverts that first
// tune before opening the library (UP) or toggling favorite (DOWN).
// 450 ms accommodates human double-click cadence (300-420 ms) plus the ADC
// debounce and the first click's synchronous NVS + LVGL station update.
constexpr int64_t kDoubleClickUs = 450 * 1000;
uint8_t s_last_tune_btn = 0;
int64_t s_last_tune_click_us = 0;
std::size_t s_pre_click_index = 0;
uint8_t s_lib_first_down_cat = 0;
std::size_t s_lib_first_down_index = 0;
bool s_lib_first_down_restore = false;
char s_post_click_url[256] = "";

void reset_tune_gesture() {
    s_last_tune_btn = 0;
    s_last_tune_click_us = 0;
    s_lib_first_down_restore = false;
    s_post_click_url[0] = '\0';
}

void toggle_favorite_with_feedback(const RadioStation &station, bool in_library) {
    if (!station.url[0] && !station.name[0]) return;
    bool full = false;
    bool error = false;
    const bool now_favorite = radio_library_toggle_favorite(station, &full, &error);
    if (error) {
        if (in_library) radio_ui_library_toast("收藏写入失败", 2000);
        else radio_ui_main_toast("收藏写入失败", 2000);
        ESP_LOGW(TAG, "Favorite toggle I/O error for '%s'", station.name);
        return;
    }
    if (full) {
        if (in_library) radio_ui_library_toast("收藏已满（最多 8 个）", 2000);
        else radio_ui_main_toast("收藏已满（最多 8 个）", 2000);
        return;
    }
    // Rebuild the playlist around favorites while pinning the currently
    // playing station at its slot (whether newly favorited, unfavorited, or
    // untouched) without bumping s_generation, so audio never drops.
    radio_player_sync_favorites(true);
    if (in_library) {
        radio_ui_library_refresh();
        radio_ui_library_toast(now_favorite ? "★ 已收藏" : "☆ 已取消收藏", 1600);
    } else {
        radio_ui_main_toast(now_favorite ? "★ 已收藏 · 已加入默认列表" : "☆ 已取消收藏", 1800);
    }
    ESP_LOGI(TAG, "Favorite %s: '%s' (total=%u)",
             now_favorite ? "added" : "removed", station.name,
             static_cast<unsigned>(radio_library_favorite_count()));
}

void stop_worker(void *arg) {
    const uint32_t minutes = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
    if (!ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(minutes * 60000u)) && s_radio_active.load()) {
        ESP_LOGI(TAG, "Voice stop timer: pausing after %u min", (unsigned)minutes);
        radio_player_set_playing(false);
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    }
    s_stop_running.store(false);
    vTaskDelete(nullptr);
}

void end_stop_timer() {
    if (!s_stop_running.load()) return;
    xTaskNotifyGive(s_stop_task);
    for (int waited = 0; s_stop_running.load() && waited < 500; waited += 10) vTaskDelay(pdMS_TO_TICKS(10));
}

bool catalog_cancelled() { return s_catalog_cancel.load() || !s_radio_active.load(); }

// First station whose name contains the spoken keywords, else the top one.
std::size_t voice_station(const RadioStation *stations, std::size_t count, const char *keywords) {
    if (keywords && keywords[0])
        for (std::size_t i = 0; i < count; ++i)
            if (radio_catalog_station_matches(stations[i].name, keywords)) return i;
    return 0;
}

std::atomic<bool> s_lib_prep_running{false};

void library_prep_worker(void *) {
    // R451: import the 355-station builtin catalog as soon as SPIFFS is mounted
    // (independent of the 4 s-delayed city catalog search), then refresh the
    // library overlay if the user already opened it.
    for (int attempt = 0; attempt < 40 && s_radio_active.load(); ++attempt) {
        if (radio_library_ensure_ready()) {
            radio_ui_library_refresh();
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    s_lib_prep_running.store(false);
    vTaskDelete(nullptr);
}

void ensure_library_async() {
    if (radio_library_is_ready() || !s_radio_active.load()) return;
    bool idle = false;
    if (!s_lib_prep_running.compare_exchange_strong(idle, true)) return;
    if (xTaskCreate(library_prep_worker, "radio_lib_prep", 4096, nullptr, 4, nullptr) != pdPASS) {
        s_lib_prep_running.store(false);
        ESP_LOGE(TAG, "Failed to create library prep task");
    }
}

// Scheme A: hold-to-accelerate station scrolling inside the library.
// A temporary 4 KiB worker exists ONLY while UP/DOWN is held after the 0.8 s
// long-press threshold; it self-deletes on release, category edge or app exit.
// It calls radio_ui_library_scroll_step() directly (never re-enters
// app_registry_dispatch_key), so it never contends for s_switch_mutex.
std::atomic<bool> s_lib_scroll_running{false};
std::atomic<bool> s_lib_scroll_stop_req{false};
std::atomic<int> s_lib_scroll_dir{0};
TaskHandle_t s_lib_scroll_task = nullptr;

void library_scroll_worker(void *) {
    const int dir = s_lib_scroll_dir.load();
    const int64_t started_us = esp_timer_get_time();
    ESP_LOGI(TAG, "Library scroll start dir=%d", dir);
    // Keep the original long-press feel: first jump one page (6 stations).
    bool more = !s_lib_scroll_stop_req.load() && radio_ui_library_scroll_step(dir * 6);
    while (more && !s_lib_scroll_stop_req.load() && s_radio_active.load()) {
        const int64_t held_ms = (esp_timer_get_time() - started_us) / 1000;
        int step = 2;
        uint32_t interval_ms = 110;   // ~18 stations/s for the first 0.5 s
        if (held_ms >= 1400) {
            step = 10;
            interval_ms = 75;         // ~133 stations/s after 1.4 s
        } else if (held_ms >= 500) {
            step = 5;
            interval_ms = 90;         // ~55 stations/s
        }
        if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(interval_ms)) != 0) break;
        if (s_lib_scroll_stop_req.load() || !s_radio_active.load()) break;
        more = radio_ui_library_scroll_step(dir * step);
    }
    // Publish exit BEFORE vTaskDelete: stop_library_scroll() joins on
    // s_lib_scroll_running so no UI teardown can race an in-flight step.
    s_lib_scroll_task = nullptr;
    s_lib_scroll_running.store(false);
    ESP_LOGI(TAG, "Library scroll stop dir=%d", dir);
    vTaskDelete(nullptr);
}

void stop_library_scroll() {
    if (!s_lib_scroll_running.load()) return;
    s_lib_scroll_stop_req.store(true);
    TaskHandle_t task = s_lib_scroll_task;
    if (task) xTaskNotifyGive(task);
    // Bounded join (<=250 ms): wait until the worker finishes its current
    // off-lock SPIFFS read, clears s_lib_scroll_task and stops touching UI.
    // Even if LVGL were busy >250 ms, the worker re-checks Page::Library
    // under the LVGL lock before touching any widget.
    for (int waited = 0; s_lib_scroll_running.load() && waited < 250; waited += 5) {
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}

void start_library_scroll(int dir) {
    if (!s_radio_active.load()) return;
    if (s_lib_scroll_running.load()) stop_library_scroll();
    s_lib_scroll_stop_req.store(false);
    s_lib_scroll_dir.store(dir);
    s_lib_scroll_running.store(true);
    if (xTaskCreate(library_scroll_worker, "radio_lib_scroll", 4096, nullptr, 4,
                    &s_lib_scroll_task) != pdPASS) {
        s_lib_scroll_running.store(false);
        s_lib_scroll_task = nullptr;
        ESP_LOGW(TAG, "Scroll task alloc failed, fallback to single page");
        radio_ui_library_page(dir * 6);
    }
}

void catalog_worker(void *arg) {
    (void)arg;
    // 🔴 2026-12-16 v1.53（主人令）：进收音机先立刻播本地记住的台，不再先掐断
    //   声音去等境外城市目录（radio-browser.info 超时会让用户干等 15s+）。
    //   先让本地台开播，延迟 4s 再后台拉目录；内存不足时直接跳过本轮目录，
    //   继续播本地台，绝不中断播放。
    for (int i = 0; i < 40 && !catalog_cancelled(); ++i) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (catalog_cancelled()) {
        s_catalog_running.store(false);
        vTaskDelete(nullptr);
        return;
    }
    ensure_library_async();
    const size_t free_bytes = esp_get_free_heap_size();
    const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    if (free_bytes < 40 * 1024 || largest < 20 * 1024) {
        ESP_LOGW(TAG, "Catalog skipped, keep playing local station (free=%u largest=%u)",
                 static_cast<unsigned>(free_bytes), static_cast<unsigned>(largest));
        s_catalog_running.store(false);
        vTaskDelete(nullptr);
        return;
    }
    ESP_LOGI(TAG, "Starting shared city station catalog search (background, free=%u largest=%u)...",
             static_cast<unsigned>(free_bytes), static_cast<unsigned>(largest));
    constexpr std::size_t kDiscoveryCapacity = 8;
    // 不再先 radio_player_set_playing(false)：本地台保持播放，目录拉到后由
    // radio_player_replace_stations_resuming 无缝更新列表（内存门槛已在上文把关）。
    auto *stations = static_cast<RadioStation *>(
        std::calloc(kDiscoveryCapacity, sizeof(RadioStation)));
    if (!stations) {
        xSemaphoreTake(s_catalog_commit, portMAX_DELAY);
        s_catalog_running.store(false);
        xSemaphoreGive(s_catalog_commit);
        ESP_LOGE(TAG, "Unable to allocate station catalog");
        vTaskDelete(nullptr);
        return;
    }
    voice_intent::Request *voice = s_voice.exchange(nullptr);
    const bool station_search = voice && voice->radio_station_only;
    RadioLocation preferred = {}, loc = {};
    std::size_t found = 0;
    if (station_search) {
        found = radio_catalog_search_station(voice->detail, stations, kDiscoveryCapacity,
                                             &loc, catalog_cancelled);
    } else {
        if (voice) {
            // A spoken city replaces the profile city for this session only.
            // The tool limits the name to this field; preferred is zero-filled.
            std::memcpy(preferred.city, voice->name,
                        std::min(std::strlen(voice->name), sizeof(preferred.city) - 1));
            std::snprintf(preferred.country_code, sizeof(preferred.country_code), "CN");
        } else {
            home_profile_t profile;
            home_profile_get(&profile);
            std::snprintf(preferred.city, sizeof(preferred.city), "%s", profile.city);
            std::snprintf(preferred.region, sizeof(preferred.region), "%s", profile.region);
            std::snprintf(preferred.search_city, sizeof(preferred.search_city), "%s", profile.radio_city);
            std::snprintf(preferred.country_code, sizeof(preferred.country_code), "%s", profile.country_code);
        }
        found = radio_catalog_discover_location(preferred, stations, kDiscoveryCapacity,
                                                &loc, catalog_cancelled, voice ? voice->detail : nullptr);
    }
    // Serialize installation/start with stop; no late playback in the next app.
    xSemaphoreTake(s_catalog_commit, portMAX_DELAY);
    const bool alive = !catalog_cancelled() && s_ui_alive.load();
    if (alive && found > 0) {
        ESP_LOGI(TAG, "Location detected: %s (%s), found %u stations", loc.city, loc.region, (unsigned)found);
        radio_ui_set_location(loc.city);
        if (voice) {
            // Explicit voice request: switch to the requested city/station.
            radio_player_replace_stations(stations, found);
            if (station_search) radio_player_set_station(voice_station(stations, found, voice->detail));
            radio_player_set_playing(true);
        } else {
            // Background refresh: merge around the current station without
            // bumping s_generation, and never override a manual pause.
            radio_player_replace_stations_resuming(stations, found);
        }
        s_catalog_installed.store(true);
    } else if (alive && station_search) {
        radio_ui_set_playback(RadioPlaybackState::Error, "没有找到匹配的电台");
    }
    delete voice;
    xSemaphoreGive(s_catalog_commit);

    // R451: keep genuine local/provincial stations (excluding the national
    // presets appended as fallback) in the Flash local categories.
    // R455: split them — the directory names city hits "当地电台 …" and
    // province hits "省内电台 …"; city rows go to category 1 本市, province
    // rows to category 2 本省. Compact in place only after the player has
    // copied its own list above.
    // R474 修：radio_cat 任务栈只有 6144 B，原代码在栈上开了
    // RadioStation city[12]+province[12]（≈10 KB）→ 任务入口即 Stack protection
    // fault、一进收音机就闪退（真机 2026-12-19 13:28 复现，崩溃点 0x4201dec0）。
    // 改为堆分配（find 完即 free），与原 stations[] 的堆分配方式一致。
    if (!catalog_cancelled() && !station_search && found > 0) {
        auto *city = static_cast<RadioStation *>(std::calloc(kRadioMaxDynamicLocal, sizeof(RadioStation)));
        auto *province = static_cast<RadioStation *>(std::calloc(kRadioMaxDynamicLocal, sizeof(RadioStation)));
        std::size_t city_found = 0;
        std::size_t province_found = 0;
        if (city && province) {
            for (std::size_t i = 0; i < found; ++i) {
                bool skip = false;
                for (const auto &preset : kRadioPresets) {
                    if (std::strcmp(stations[i].url, preset.url) == 0) {
                        skip = true;
                        break;
                    }
                }
                // R453: drop dynamic entries whose URL is already in the builtin
                // local slice (or an earlier dynamic entry). Otherwise the local
                // categories list the same stream twice, and favoriting the second
                // copy toggles OFF the favorite the user just added from the first.
                if (!skip && stations[i].url[0]) {
                    skip = radio_library_is_builtin_local_url(stations[i].url);
                    for (std::size_t j = 0; j < city_found && !skip; ++j) {
                        skip = std::strcmp(city[j].url, stations[i].url) == 0;
                    }
                    for (std::size_t j = 0; j < province_found && !skip; ++j) {
                        skip = std::strcmp(province[j].url, stations[i].url) == 0;
                    }
                }
                if (skip) continue;
                // "当地电台" = city query result (本市); "省内电台"/"地区电台" = province.
                const bool is_province = std::strstr(stations[i].description, "省内电台") != nullptr ||
                                         std::strstr(stations[i].description, "地区电台") != nullptr;
                if (is_province) {
                    if (province_found < kRadioMaxDynamicLocal) {
                        province[province_found++] = stations[i];
                    }
                } else if (city_found < kRadioMaxDynamicLocal) {
                    city[city_found++] = stations[i];
                }
            }
            if ((city_found > 0 || province_found > 0) &&
                radio_library_update_local(city, city_found, province, province_found) &&
                radio_ui_library_is_open()) {
                radio_ui_library_refresh();
            }
        }
        std::free(city);
        std::free(province);
    }
    std::free(stations);
    s_catalog_running.store(false);
    vTaskDelete(nullptr);
}

void start_catalog() {
#ifdef PASSPORT_RADIO_HLS_TEST
    // Keep the known test matrix visible; city discovery would replace it.
    radio_ui_set_location("全球电台测试");
    radio_player_set_playing(true);
    return;
#endif
    if (!s_catalog_commit) return;
    // v1.53：进收音机先立刻开播本地记住的台，境外城市目录由 worker 延迟后台补齐。
    radio_player_set_playing(true);
    xSemaphoreTake(s_catalog_commit, portMAX_DELAY);
    bool idle = false;
    // Reserve before task creation; a fast worker cannot leave a stale handle.
    if (!s_radio_active.load() || !s_player_ready.load() || s_catalog_installed.load() ||
        !s_catalog_running.compare_exchange_strong(idle, true)) {
        xSemaphoreGive(s_catalog_commit);
        return;
    }
    s_catalog_cancel.store(false);
    if (xTaskCreate(catalog_worker, "radio_cat", 6144, nullptr, 5, nullptr) != pdPASS) {
        s_catalog_running.store(false);
        ESP_LOGE(TAG, "Failed to create catalog task");
        radio_player_set_playing(true);
    }
    xSemaphoreGive(s_catalog_commit);
}

void on_wifi_event(WifiEvent event, const std::string &data) {
    if (!s_radio_active.load()) return;

    if (event == WifiEvent::Connected) {
        ESP_LOGI(TAG, "Wi-Fi connected: %s", data.c_str());
        s_wifi_connected.store(true);
        radio_ui_set_network(true, ("已连接: " + data).c_str());
        if (!s_player_ready.load()) return;
        radio_player_set_network(true);

        start_catalog();
    } else if (event == WifiEvent::Disconnected) {
        ESP_LOGI(TAG, "Wi-Fi disconnected: %s", data.c_str());
        s_wifi_connected.store(false);
        radio_ui_set_network(false, "Wi-Fi已断开");
        if (s_player_ready.load()) radio_player_set_network(false);
    }
}

} // namespace

void radio_app_init(void) {
    ESP_LOGI(TAG, "Initializing Radio App subsystems...");
    radio_ui_init();
    static StaticSemaphore_t catalog_commit_storage;
    s_catalog_commit = xSemaphoreCreateMutexStatic(&catalog_commit_storage);
}

void radio_app_start(void) {
    ESP_LOGI(TAG, "Starting Radio App...");
    if (s_radio_active.load()) {
        ESP_LOGW(TAG, "Radio App is already active");
        return;
    }
    const voice_intent::Request request = voice_intent::take(APP_ID_RADIO);
    if (request.source == voice_intent::Source::Radio) {
        delete s_voice.exchange(new (std::nothrow) voice_intent::Request(request));
        if (request.stop_minutes) {
            end_stop_timer();
            s_stop_running.store(true);
            if (xTaskCreate(stop_worker, "radio_stop", 2048,
                            reinterpret_cast<void *>(static_cast<uintptr_t>(request.stop_minutes)), 4,
                            &s_stop_task) != pdPASS) s_stop_running.store(false);
        }
    }
    // 1. 显示 Radio UI 界面
    stop_library_scroll();
    reset_tune_gesture();
    radio_ui_show_main();
    radio_ui_set_volume(radio_player_volume());
    if (!s_catalog_commit || s_catalog_running.load()) {
        s_ui_alive.store(true);
        radio_ui_set_playback(RadioPlaybackState::Error, "目录仍在退出，请稍后重试");
        return;
    }

    // A previous bounded stop may have retained a slow stream worker to avoid
    // freeing decoder/I2S resources underneath it.  Finish that cleanup before
    // creating the next session; never allow two player owners to coexist.
    if (s_player_ready.load()) {
        if (!radio_player_deinit(2000)) {
            s_radio_active.store(false);
            s_ui_alive.store(true);
            radio_ui_set_playback(RadioPlaybackState::Error,
                                  "上次音频仍在退出，请稍后重试");
            ESP_LOGE(TAG, "Previous player worker is still alive; refusing a second owner");
            return;
        }
        s_player_ready.store(false);
    }

    if (!radio_player_init()) {
        s_player_ready.store(false);
        s_radio_active.store(false);
        s_ui_alive.store(true);
        radio_ui_set_playback(RadioPlaybackState::Error, "内存不足，音频启动失败");
        return;
    }
    s_player_ready.store(true);
    s_catalog_installed.store(false); // stations were reset to presets above
    s_radio_active.store(true);
    s_ui_alive.store(true);
    ensure_library_async();
    // Continuous radio playback is latency-sensitive. Keep the Wi-Fi modem
    // awake for the radio session so HLS segment reads do not wait for DTIM.
    WifiManager::GetInstance().SetPowerSaveLevel(WifiPowerSaveLevel::PERFORMANCE);
    radio_player_set_playing(false);

    // 2. 挂接全局 Wi-Fi 事件回调
    WifiManager::GetInstance().SetEventCallback(on_wifi_event);
    if (!WifiManager::GetInstance().IsConnected()) {
        ESP_LOGI(TAG, "Wi-Fi not connected yet, checking station...");
        if (!SsidManager::GetInstance().GetSsidList().empty()) {
            radio_ui_set_network(false, "正在连接网络...");
            WifiManager::GetInstance().StartStation();
        } else {
            radio_ui_set_playback(RadioPlaybackState::Error, "请在手机设置中配网");
        }
    } else {
        radio_ui_set_network(true, "Wi-Fi已连接");
        radio_player_set_network(true);
        start_catalog();
    }

    // 3. 目录查询释放 HTTP/cJSON 内存后再启动播放。
}

bool radio_app_prepare_stop(void) {
    // Match catalog installation's lock: it must not resume playback after
    // this cancellation has stopped the player.
    if (s_catalog_commit) xSemaphoreTake(s_catalog_commit, portMAX_DELAY);
    s_catalog_cancel.store(true);
    if (s_radio_active.exchange(false) && s_player_ready.load())
        radio_player_set_playing(false);
    if (s_catalog_commit) xSemaphoreGive(s_catalog_commit);
    stop_library_scroll();
    if (s_catalog_running.load()) return false;
    if (s_player_ready.load()) {
        if (!radio_player_deinit(0)) return false;
        s_player_ready.store(false);
    }
    return true;
}

void radio_app_stop(void) {
    ESP_LOGI(TAG, "Stopping Radio App (keeping global Wi-Fi active)...");
    if (s_catalog_commit) xSemaphoreTake(s_catalog_commit, portMAX_DELAY);
    s_catalog_cancel.store(true);
    s_radio_active.store(false);
    if (s_catalog_commit) xSemaphoreGive(s_catalog_commit);
    stop_library_scroll();

    // 1. 停止播放并等待拉流线程退出
    if (s_player_ready.load()) {
        radio_player_set_playing(false);
        radio_player_wait_idle(3500);
    }

    // 2. 2026-09-13 修复(C2):目录任务**必须 join**。原来只置标志就返回,
    //    任务还占着 6144B 栈 + 24KB 响应缓冲(单次 HTTP 最长 5s),紧接着进
    //    小智/语音时极易分配失败。这里等 5s 上界,超时也不 vTaskDelete
    //    (它可能正持堆锁),只记日志由它自行退出。
    s_ui_alive.store(false);
    end_stop_timer();
    int waited_ms = 0;
    while (s_catalog_running.load() && waited_ms < 5000) {
        vTaskDelay(pdMS_TO_TICKS(50));
        waited_ms += 50;
    }
    if (s_catalog_running.load()) {
        ESP_LOGW(TAG, "catalog task still running after 5s; left to exit by itself");
    }

    // An unused voice request (no catalog ran) must not apply to a later visit.
    if (!s_catalog_running.load()) delete s_voice.exchange(nullptr);

    // 3. 移除事件回调，保留全局 Wi-Fi 连接
    WifiManager::GetInstance().SetEventCallback(nullptr);

    // 4. Radio is a session, not a boot-lifetime service. Release the 7KB
    // stream task, decoder registry, codec objects and I2S DMA before the next
    // app (especially Xiaozhi) tries to allocate a large contiguous block.
    if (s_player_ready.load()) {
        if (radio_player_deinit(5000)) s_player_ready.store(false);
    }

    // 5. Restore the app-wide balanced setting after the stream owner exits.
    WifiManager::GetInstance().SetPowerSaveLevel(WifiPowerSaveLevel::BALANCED);

    // 6. 隐藏 Radio UI 并暂停高频定时器
    reset_tune_gesture();
    radio_ui_hide();

    ESP_LOGI(TAG, "Radio App stopped. free=%u largest=%u",
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
}

bool radio_app_on_back(void) {
    reset_tune_gesture();
    if (radio_ui_library_is_open()) {
        // Long OK inside the library only closes the overlay; the background
        // station keeps streaming untouched.
        stop_library_scroll();
        radio_ui_close_library();
        return true;
    }
    return false;
}

void radio_app_on_key(uint8_t btn, app_btn_event_t event, uint16_t mv) {
    (void)mv;
    if (!s_player_ready.load()) return;

    if (radio_ui_library_is_open()) {
        if (event == BTN_EVT_LONG_UP || event == BTN_EVT_RELEASE) {
            if (btn == BSP_BTN_UP || btn == BSP_BTN_DOWN) stop_library_scroll();
            return;
        }
        if (event == BTN_EVT_CLICK) {
            stop_library_scroll();
            if (btn == BSP_BTN_UP) {
                reset_tune_gesture();
                radio_ui_library_move(-1);
            } else if (btn == BSP_BTN_DOWN) {
                const int64_t now = esp_timer_get_time();
                const bool is_double = s_last_tune_btn == BSP_BTN_DOWN &&
                    now - s_last_tune_click_us <= kDoubleClickUs;
                const bool restore_cursor = s_lib_first_down_restore;
                const uint8_t first_cat = s_lib_first_down_cat;
                const std::size_t first_index = s_lib_first_down_index;
                reset_tune_gesture();
                if (is_double) {
                    // Restore the exact (category, row) from BEFORE the first
                    // click. This covers in-category moves AND last-row category
                    // crossings without guessing from the current UI state.
                    if (restore_cursor) {
                        radio_ui_library_restore_cursor(first_cat, first_index);
                    }
                    RadioStation selected = {};
                    if (radio_ui_library_selected(&selected)) {
                        toggle_favorite_with_feedback(selected, true);
                    }
                } else {
                    s_last_tune_btn = BSP_BTN_DOWN;
                    s_last_tune_click_us = now;
                    // If the first click started on an empty category (e.g. 0
                    // favorites into Local), keep the newly highlighted row.
                    bool had_row = false;
                    s_lib_first_down_restore =
                        radio_ui_library_cursor(&s_lib_first_down_cat,
                                                &s_lib_first_down_index, &had_row) && had_row;
                    radio_ui_library_move(1);
                }
            } else if (btn == BSP_BTN_OK) {
                reset_tune_gesture();
                RadioStation selected = {};
                if (radio_ui_library_selected(&selected)) {
                    if (radio_player_play_library_station(selected)) {
                        radio_player_set_playing(true);
                    }
                    radio_ui_close_library();
                }
            }
        } else if (event == BTN_EVT_LONG) {
            reset_tune_gesture();
            if (btn == BSP_BTN_UP) start_library_scroll(-1);
            else if (btn == BSP_BTN_DOWN) start_library_scroll(1);
        } else if (event == BTN_EVT_PRESS && btn != BSP_BTN_UP && btn != BSP_BTN_DOWN) {
            // Keep pending UP/DOWN first-click state across the second physical
            // press of a double-click (same rule as the main radio screen).
            reset_tune_gesture();
            stop_library_scroll();
        }
        return;
    }

    if (event == BTN_EVT_CLICK) {
        if (btn == BSP_BTN_UP || btn == BSP_BTN_DOWN) {
            const int64_t now = esp_timer_get_time();
            const bool is_double = s_last_tune_btn == btn &&
                now - s_last_tune_click_us <= kDoubleClickUs;
            if (is_double) {
                const std::size_t revert_index = s_pre_click_index;
                char expected_url[sizeof(s_post_click_url)];
                std::memcpy(expected_url, s_post_click_url, sizeof(expected_url));
                reset_tune_gesture();
                // Undo the first click's tune so double-UP opens the library
                // on the original station and double-DOWN favorites it.
                const RadioStation current =
                    radio_player_station(radio_player_station_index());
                if (expected_url[0] && std::strcmp(current.url, expected_url) == 0) {
                    radio_player_set_station(revert_index);
                }
                if (btn == BSP_BTN_UP) {
                    radio_ui_show_library();
                    ensure_library_async();
                } else {
                    toggle_favorite_with_feedback(
                        radio_player_station(radio_player_station_index()), false);
                }
            } else {
                s_last_tune_btn = btn;
                s_last_tune_click_us = now;
                s_pre_click_index = radio_player_station_index();
                radio_player_select_relative(btn == BSP_BTN_UP ? 1 : -1);
                std::snprintf(s_post_click_url, sizeof(s_post_click_url), "%s",
                              radio_player_station(radio_player_station_index()).url);
            }
        } else if (btn == BSP_BTN_OK) {
            reset_tune_gesture();
            // "OK" 短按：播放 / 暂停切换
            radio_player_toggle();
        }
    } else if (event == BTN_EVT_LONG) {
        reset_tune_gesture();
        if (btn == BSP_BTN_UP) {
            // "+" 长按: 音量增加
            uint8_t cur = radio_player_volume();
            uint8_t next = cur >= 90 ? 100 : cur + 10;
            radio_player_set_volume(next);
            ESP_LOGI(TAG, "Radio volume up: %u -> %u", cur, next);
        } else if (btn == BSP_BTN_DOWN) {
            // "-" 长按: 音量减小
            uint8_t cur = radio_player_volume();
            uint8_t next = cur <= 10 ? 0 : cur - 10;
            radio_player_set_volume(next);
            ESP_LOGI(TAG, "Radio volume down: %u -> %u", cur, next);
        }
    } else if (event == BTN_EVT_PRESS && btn != BSP_BTN_UP && btn != BSP_BTN_DOWN) {
        reset_tune_gesture();
    }
}

const passport_app_t g_radio_app = {
    .id = APP_ID_RADIO,
    .name = "城市收音机",
    .en_name = "RADIO",
    .desc = "收听城市网络电台\n上下换台，确定播放",
    .tag = "直连",
    .theme_color = 0xFFB74D,
    .init = radio_app_init,
    .start = radio_app_start,
    .stop = radio_app_stop,
    .on_key = radio_app_on_key,
    .prepare_stop = radio_app_prepare_stop,
    .on_back = radio_app_on_back,
};
