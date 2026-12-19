#pragma once

#include "radio_player.h"

#include <cstddef>
#include <cstdint>

struct WifiNetworkView {
    char ssid[33];
    int8_t rssi;
    bool secure;
};

#include "launcher/wifi_keyboard.h"

enum class RadioSettingsPage {
    Menu,
    Volume,
    City,
    SleepTimer,
    Display,
    WifiMenu,
    SavedWifi,
    WifiAction,
    WifiDeleteConfirm,
};

bool radio_ui_init();
void radio_ui_show_main();
void radio_ui_hide();
void radio_ui_deinit();
void radio_ui_show_config(const char *ssid, const char *url);
void radio_ui_show_wifi_list(const WifiNetworkView *networks, std::size_t count,
                             std::size_t selected, bool scanning,
                             const char *setup_ap_ssid, bool can_cancel = false);
void radio_ui_show_wifi_keyboard(const char *ssid, std::size_t password_length,
                                 WifiKeyboardPage page, std::size_t selected,
                                 const char *status = nullptr);
void radio_ui_show_wifi_connecting(const char *ssid, const char *detail);
void radio_ui_show_wifi_success(const char *ssid);
const char *radio_ui_wifi_key(WifiKeyboardPage page, std::size_t index);
std::size_t radio_ui_wifi_key_count(WifiKeyboardPage page);
void radio_ui_set_network(bool connected, const char *detail);
void radio_ui_set_location(const char *location);
void radio_ui_set_station(std::size_t index, std::size_t count,
                          const RadioStation &station);
void radio_ui_set_playback(RadioPlaybackState state, const char *detail = nullptr);
void radio_ui_set_audio_levels(const uint8_t *levels, std::size_t count);
void radio_ui_show_settings(RadioSettingsPage page, std::size_t selected,
                            uint8_t volume);
void radio_ui_show_saved_wifi(const char *const *ssids, std::size_t count,
                              std::size_t selected);
void radio_ui_show_wifi_action(const char *ssid, std::size_t selected);
void radio_ui_show_wifi_delete_confirm(const char *ssid, std::size_t selected);
void radio_ui_show_easter_egg(const char *message);
bool radio_ui_show_easter_egg_frame(const uint8_t *jpeg, std::size_t size,
                                    uint16_t width, uint16_t height);
void radio_ui_finish_easter_egg();
void radio_ui_set_volume(uint8_t volume);

// R451: Station library overlay (240x320, 6 visible rows, 16 fine-grained tags).
bool radio_ui_library_is_open();
void radio_ui_show_library();
void radio_ui_close_library();
// Short click: moves cursor; crossing top/bottom boundary switches category
// and WRAPS AROUND (R455: last category + DOWN returns to 0 收藏; 0 + UP goes
// to the last category).
// Returns 0 only when no row can be selected at all, 1 when moved within
// the same category, 2 when the move crossed into an adjacent category.
int radio_ui_library_move(int delta);
// Long press: fast page scroll within the current category (clamped).
void radio_ui_library_page(int delta);
// Scheme A hold-to-accelerate step: moves cursor by `delta` rows inside the
// current category and updates the top progress bar. Returns true while the
// cursor can still advance further in that direction; false at the outer edge
// or when the library is closed (the auto-scroll worker stops on false).
bool radio_ui_library_scroll_step(int delta);
// Exact cursor snapshot/restore for double-DOWN disambiguation. Restoring the
// exact (category, row) avoids heuristic edge cases when favorites shrink.
bool radio_ui_library_cursor(uint8_t *out_category, std::size_t *out_index, bool *out_has_row);
bool radio_ui_library_restore_cursor(uint8_t category, std::size_t index);
// Returns the currently highlighted station (for OK play / double-DOWN fav).
bool radio_ui_library_selected(RadioStation *out);
void radio_ui_library_refresh();
void radio_ui_library_toast(const char *text, uint32_t duration_ms = 1800);
// Transient hint on the main page's action line (e.g. favorite added/full).
void radio_ui_main_toast(const char *text, uint32_t duration_ms = 1800);
