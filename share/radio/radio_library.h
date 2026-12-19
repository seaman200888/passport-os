#pragma once

#include "radio_player.h"

#include <cstddef>
#include <cstdint>

// R451/R453: Flash station library + favorites playlist.
// Category 0 is the virtual "我的收藏" view; 1..16 are contiguous slices in
// /storage/radio_lib_v1.bin (~13-31 builtin stations per tag). No directory
// is loaded into SRAM.
//
// R455 分类重排（17 类）：0 收藏 / 1 本市 / 2 本省 / 3 外语台 / 4 央广财经 …
// 1「本市」只放 IP 定位后动态发现的「当地电台」；2「本省」放动态「省内电台」
// + 内置浙江台；3「外语台」为新增（英/日/韩/法/德/西）。分类数变化导致
// 磁盘库格式版本升级，旧库在首次打开时自动重建。
inline constexpr uint8_t kRadioCatFavorites = 0;
inline constexpr uint8_t kRadioCatLocalCity = 1;     // 本市（IP 动态）
inline constexpr uint8_t kRadioCatLocalProvince = 2; // 本省（IP 动态 + 内置浙江台）
inline constexpr uint8_t kRadioCatForeign = 3;       // 外语台
inline constexpr uint8_t kRadioCatFinance = 4;
inline constexpr uint8_t kRadioCatEastNews = 5;
inline constexpr uint8_t kRadioCatSouthNews = 6;
inline constexpr uint8_t kRadioCatNorthNews = 7;
inline constexpr uint8_t kRadioCatWestNews = 8;
inline constexpr uint8_t kRadioCatClassicMusic = 9;
inline constexpr uint8_t kRadioCatPopMusic = 10;
inline constexpr uint8_t kRadioCatCityMusic = 11;
inline constexpr uint8_t kRadioCatFeatured = 12;
inline constexpr uint8_t kRadioCatLifestyle = 13;
inline constexpr uint8_t kRadioCatNorthTraffic = 14;
inline constexpr uint8_t kRadioCatSouthTraffic = 15;
inline constexpr uint8_t kRadioCatOpera = 16;
inline constexpr uint8_t kRadioCatKids = 17;
inline constexpr uint8_t kRadioCategoryCount = 18;

inline constexpr std::size_t kRadioMaxFavorites = 8;
// Dynamic IP-discovered local stations stored ahead of the builtin slices.
// 本市最多 12 个（前 12 条动态记录），本省最多 12 个（紧随其后的 12 条）。
inline constexpr std::size_t kRadioMaxDynamicLocal = 12;

const char *radio_library_category_name(uint8_t category);
bool radio_library_is_ready();
// Monotonic change counter (favorites, builtin import, dynamic local update).
// Lets the UI refresh cached rows without polling SPIFFS on every frame.
uint32_t radio_library_version();

// Imports builtin stations into SPIFFS on first use. Never formats the
// partition (home_profile owns mount/format). Returns false while unmounted.
// Safe to call from a background worker.
bool radio_library_ensure_ready();

// Number of entries in `category` (0 = favorites, 1..15 = Flash library).
std::size_t radio_library_category_count(uint8_t category);

// Reads up to `capacity` entries starting at `offset` within `category`.
// When `out_favorite` is given, fills whether each returned row is favorited.
// Returns the number of entries actually read.
std::size_t radio_library_read_page(uint8_t category, std::size_t offset,
                                    RadioStation *out, std::size_t capacity,
                                    bool *out_favorite = nullptr);

bool radio_library_read_at(uint8_t category, std::size_t index,
                           RadioStation *out, bool *out_favorite = nullptr);

// Favorites (0..8), deduplicated by stream URL.
std::size_t radio_library_favorite_count();
bool radio_library_is_favorite(const RadioStation &station);
// Returns true when `station` is favorited after the call, false when removed.
// Sets `out_full` when adding was rejected because 8 favorites already exist.
// Sets `out_error` when the flash read/write failed (so callers do not mistake
// an I/O error for a successful removal).
bool radio_library_toggle_favorite(const RadioStation &station, bool *out_full = nullptr,
                                   bool *out_error = nullptr);
std::size_t radio_library_read_favorites(RadioStation *out, std::size_t capacity);

// True when `url` is already present in the builtin local-city slice.
// Lets the catalog worker drop duplicate IP-discovered entries before writing.
bool radio_library_is_builtin_local_url(const char *url);

// R455: Replaces the dynamic local prefixes. `city` (category 1 本市) is
// stored at the head of the library, followed by `province` (category 2 本省).
// Builtin entries and favorites are untouched; identical lists skip flash
// writes entirely.
bool radio_library_update_local(const RadioStation *city, std::size_t city_count,
                                const RadioStation *province, std::size_t province_count);
