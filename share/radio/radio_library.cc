#include "radio_library.h"
#include "radio_library_data.h"

#include "esp_log.h"
#include "esp_spiffs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

namespace {

constexpr char kTag[] = "radio_library";
constexpr char kPartitionLabel[] = "storage";
constexpr char kLibPath[] = "/storage/radio_lib_v1.bin";
constexpr char kLibTmpPath[] = "/storage/radio_lib_tmp.bin";
constexpr char kFavPath[] = "/storage/radio_fav_v1.bin";
constexpr uint32_t kLibMagic = 0x5A524C31;  // "ZRL1"
constexpr uint32_t kFavMagic = 0x5A464131;  // "ZFA1"
// v2: 16 fine-grained tags (~30 stations each) instead of 7 coarse buckets.
// Old v1 files fail read_header() and are rebuilt automatically on first open.
// v3 (R455): 17 categories — 1 本市 / 2 本省 (dynamic city + province) / 3 外语台.
// Dynamic records sit at [0, city_count + province_count): city records first
// (category 1), province records next (category 2), then builtin slices.
// Old v2 files fail read_header() and are rebuilt automatically on first open.
constexpr uint16_t kFormatVersion = 3;

struct RadioLibraryHeader {
    uint32_t magic;
    uint16_t version;
    uint16_t builtin_count;
    // Total dynamic records (city + province). Kept as one field so the header
    // layout/size stays identical to v2; each side is capped at
    // kRadioMaxDynamicLocal, so the combined count may reach 2x that.
    uint16_t local_count;
    // In-file record slices for categories 1..17 (category 0 is virtual).
    // Dynamic records sit at [0, local_count): category 1 = [0, city_count)
    // and category 2 = [city_count, local_count), builtin city/province rows
    // following inside their own category slices.
    uint16_t cat_offset[kRadioCategoryCount];
    uint16_t cat_count[kRadioCategoryCount];
    uint32_t crc;
};

struct RadioLibraryRecord {
    RadioStation station;
    uint8_t category;
    uint8_t is_local;
    uint16_t reserved;
    uint32_t crc;
};

struct RadioFavoritesHeader {
    uint32_t magic;
    uint32_t count;
    uint32_t crc;  // FNV-1a over the `count` RadioStation entries
};

static_assert(sizeof(RadioLibraryRecord) == 428, "Flash record layout changed");
static_assert(offsetof(RadioLibraryHeader, crc) == (10 + 4 * kRadioCategoryCount + 3) / 4 * 4,
              "Flash header layout changed");
static_assert(sizeof(RadioLibraryHeader) == (14 + 4 * kRadioCategoryCount + 3) / 4 * 4,
              "Flash header size changed");
static_assert(sizeof(RadioFavoritesHeader) == 12, "Favorites header layout changed");

StaticSemaphore_t s_lock_storage;
StaticSemaphore_t s_write_lock_storage;
SemaphoreHandle_t s_lock = nullptr;
SemaphoreHandle_t s_write_lock = nullptr;
bool s_ready = false;
std::atomic<uint32_t> s_version{1};

uint32_t fnv1a_update(uint32_t hash, const void *data, std::size_t size) {
    const auto *bytes = static_cast<const uint8_t *>(data);
    for (std::size_t i = 0; i < size; ++i) {
        hash = (hash ^ bytes[i]) * 16777619u;
    }
    return hash;
}

template <typename T>
uint32_t struct_crc(const T &value) {
    return fnv1a_update(2166136261u, &value, offsetof(T, crc));
}

class LockGuard {
public:
    LockGuard() {
        if (!s_lock) s_lock = xSemaphoreCreateMutexStatic(&s_lock_storage);
        if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    ~LockGuard() {
        if (s_lock) xSemaphoreGive(s_lock);
    }
};

// Serializes the two library writers (builtin import / dynamic local update)
// across the whole tmp-file build WITHOUT holding s_lock, so UI readers are
// never blocked behind a 150 KB SPIFFS rewrite + garbage collection.
class WriteGuard {
public:
    WriteGuard() {
        if (!s_write_lock) s_write_lock = xSemaphoreCreateMutexStatic(&s_write_lock_storage);
        if (s_write_lock) xSemaphoreTake(s_write_lock, portMAX_DELAY);
    }
    ~WriteGuard() {
        if (s_write_lock) xSemaphoreGive(s_write_lock);
    }
};

bool storage_mounted() {
    return esp_spiffs_mounted(kPartitionLabel);
}

// ESP-IDF v5.5 SPIFFS registers only read_p/write_p/lseek_p (no pread_p/pwrite_p),
// so positional I/O must go through lseek() + read()/write().
bool read_exact(int fd, void *dst, std::size_t bytes, off_t offset) {
    auto *out = static_cast<uint8_t *>(dst);
    std::size_t done = 0;
    while (done < bytes) {
        if (lseek(fd, offset + static_cast<off_t>(done), SEEK_SET) < 0) {
            if (errno == EINTR) continue;
            ESP_LOGW(kTag, "lseek read failed at %ld: errno=%d", static_cast<long>(offset), errno);
            return false;
        }
        const ssize_t n = read(fd, out + done, bytes - done);
        if (n < 0) {
            if (errno == EINTR) continue;
            ESP_LOGW(kTag, "read failed at %ld: errno=%d", static_cast<long>(offset), errno);
            return false;
        }
        if (n == 0) return false;
        done += static_cast<std::size_t>(n);
    }
    return true;
}

bool write_exact(int fd, const void *src, std::size_t bytes, off_t offset) {
    const auto *in = static_cast<const uint8_t *>(src);
    std::size_t done = 0;
    while (done < bytes) {
        if (lseek(fd, offset + static_cast<off_t>(done), SEEK_SET) < 0) {
            if (errno == EINTR) continue;
            ESP_LOGW(kTag, "lseek write failed at %ld: errno=%d", static_cast<long>(offset), errno);
            return false;
        }
        const ssize_t n = write(fd, in + done, bytes - done);
        if (n < 0) {
            if (errno == EINTR) continue;
            ESP_LOGW(kTag, "write failed at %ld: errno=%d", static_cast<long>(offset), errno);
            return false;
        }
        if (n == 0) return false;
        done += static_cast<std::size_t>(n);
    }
    return true;
}

void copy_text(char *target, std::size_t capacity, const char *source) {
    if (!target || capacity == 0) return;
    if (!source) source = "";
    std::size_t n = std::min(capacity - 1, std::strlen(source));
    while (n && (static_cast<unsigned char>(source[n]) & 0xC0) == 0x80) --n;
    std::memcpy(target, source, n);
    target[n] = '\0';
}

RadioStation sanitize_station(const char *name, const char *description,
                              const char *url, uint16_t frequency) {
    RadioStation station = {};
    copy_text(station.name, sizeof(station.name), name);
    copy_text(station.description, sizeof(station.description), description);
    copy_text(station.url, sizeof(station.url), url);
    station.frequency_decihz = frequency;
    return station;
}

RadioLibraryRecord make_record(const RadioStation &station, uint8_t category, bool is_local) {
    RadioLibraryRecord record = {};
    record.station = station;
    record.category = category;
    record.is_local = is_local ? 1 : 0;
    record.crc = struct_crc(record);
    return record;
}

bool read_header(int fd, RadioLibraryHeader *header) {
    if (!read_exact(fd, header, sizeof(*header), 0)) return false;
    if (header->magic != kLibMagic || header->version != kFormatVersion ||
        header->builtin_count != kBuiltinRadioCount ||
        header->local_count > 2 * kRadioMaxDynamicLocal ||
        struct_crc(*header) != header->crc) {
        return false;
    }
    return true;
}

bool read_record(int fd, uint32_t index, RadioLibraryRecord *record) {
    if (!read_exact(fd, record, sizeof(*record),
                    static_cast<off_t>(sizeof(RadioLibraryHeader) + index * sizeof(*record)))) {
        return false;
    }
    if (struct_crc(*record) != record->crc || !record->station.url[0]) return false;
    record->station.name[sizeof(record->station.name) - 1] = '\0';
    record->station.description[sizeof(record->station.description) - 1] = '\0';
    record->station.url[sizeof(record->station.url) - 1] = '\0';
    return true;
}

bool compute_favorites_crc(int fd, uint32_t count, uint32_t *crc_out) {
    uint32_t hash = 2166136261u;
    RadioStation station = {};
    for (uint32_t i = 0; i < count; ++i) {
        if (!read_exact(fd, &station, sizeof(station),
                        static_cast<off_t>(sizeof(RadioFavoritesHeader) + i * sizeof(station)))) {
            return false;
        }
        hash = fnv1a_update(hash, &station, sizeof(station));
    }
    *crc_out = hash;
    return true;
}

bool load_favorites_header(int fd, RadioFavoritesHeader *header) {
    if (!read_exact(fd, header, sizeof(*header), 0)) return false;
    if (header->magic != kFavMagic || header->count > kRadioMaxFavorites) {
        header->count = 0;
        return false;
    }
    uint32_t crc = 0;
    if (!compute_favorites_crc(fd, header->count, &crc) || crc != header->crc) {
        header->count = 0;
        return false;
    }
    return true;
}

bool commit_favorites_header(int fd, uint32_t count) {
    RadioFavoritesHeader header = {};
    header.magic = kFavMagic;
    header.count = count;
    if (!compute_favorites_crc(fd, count, &header.crc)) return false;
    return write_exact(fd, &header, sizeof(header), 0) && fsync(fd) == 0;
}

// ESP-IDF v5.5 SPIFFS spiffs_mode_conv() only maps O_CREAT when combined with
// O_EXCL, O_TRUNC or O_APPEND; a bare O_RDWR | O_CREAT silently drops O_CREAT
// and fails with ENOENT when the favorites file does not exist yet.
int open_favorites_rw() {
    if (!storage_mounted()) return -1;
    int fd = open(kFavPath, O_RDWR);
    if (fd >= 0) return fd;
    if (errno != ENOENT) return -1;
    fd = open(kFavPath, O_RDWR | O_CREAT | O_EXCL, 0644);
    if (fd >= 0) return fd;
    if (errno == EEXIST) return open(kFavPath, O_RDWR);
    return -1;
}

bool same_station(const RadioStation &a, const RadioStation &b) {
    if (a.url[0] && b.url[0]) return std::strcmp(a.url, b.url) == 0;
    return a.name[0] && b.name[0] && std::strcmp(a.name, b.name) == 0;
}

// Caller must hold LockGuard so a concurrent update_local()/rename() can never
// swap the library file between reading its header and its records.
std::size_t category_count_locked(uint8_t category) {
    if (category == kRadioCatFavorites) {
        if (!storage_mounted()) return 0;
        int fd = open(kFavPath, O_RDONLY);
        if (fd < 0) return 0;
        RadioFavoritesHeader header = {};
        // Header-only check: read_page() validates the full CRC before
        // exposing any favorite entry, so counting rows needs just 12 bytes.
        const bool ok = read_exact(fd, &header, sizeof(header), 0) &&
                        header.magic == kFavMagic && header.count <= kRadioMaxFavorites;
        close(fd);
        return ok ? header.count : 0;
    }
    if (category >= kRadioCategoryCount || !s_ready) return 0;
    int fd = open(kLibPath, O_RDONLY);
    if (fd < 0) return 0;
    RadioLibraryHeader header = {};
    const bool ok = read_header(fd, &header);
    close(fd);
    return ok ? header.cat_count[category] : 0;
}

bool is_favorite_locked(const RadioStation &station) {
    if ((!station.url[0] && !station.name[0]) || !storage_mounted()) return false;
    int fd = open(kFavPath, O_RDONLY);
    if (fd < 0) return false;
    RadioFavoritesHeader header = {};
    if (!load_favorites_header(fd, &header)) {
        close(fd);
        return false;
    }
    RadioStation current = {};
    bool found = false;
    for (uint32_t i = 0; i < header.count; ++i) {
        if (!read_exact(fd, &current, sizeof(current),
                        static_cast<off_t>(sizeof(RadioFavoritesHeader) + i * sizeof(current)))) {
            break;
        }
        if (same_station(current, station)) {
            found = true;
            break;
        }
    }
    close(fd);
    return found;
}

}  // namespace

const char *radio_library_category_name(uint8_t category) {
    switch (category) {
        case kRadioCatFavorites: return "我的收藏";
        case kRadioCatLocalCity: return "本市";
        case kRadioCatLocalProvince: return "本省";
        case kRadioCatForeign: return "外语台";
        case kRadioCatFinance: return "央广财经";
        case kRadioCatEastNews: return "华东新闻";
        case kRadioCatSouthNews: return "华南新闻";
        case kRadioCatNorthNews: return "北方新闻";
        case kRadioCatWestNews: return "西部综合";
        case kRadioCatClassicMusic: return "经典音乐";
        case kRadioCatPopMusic: return "流行金曲";
        case kRadioCatCityMusic: return "城市音乐";
        case kRadioCatFeatured: return "特色电台";
        case kRadioCatLifestyle: return "文艺生活";
        case kRadioCatNorthTraffic: return "北方交通";
        case kRadioCatSouthTraffic: return "南方交通";
        case kRadioCatOpera: return "戏曲评书";
        case kRadioCatKids: return "少儿故事";
        default: return "电台库";
    }
}

bool radio_library_is_ready() {
    return s_ready;
}

uint32_t radio_library_version() {
    return s_version.load(std::memory_order_acquire);
}

bool radio_library_ensure_ready() {
    if (s_ready) return true;
    if (!storage_mounted()) return false;
    // Serialize writers without holding s_lock across the ~150 KB tmp build,
    // so UI readers are never blocked behind flash erase/write + GC.
    WriteGuard write_guard;
    if (s_ready) return true;
    {
        LockGuard guard;
        int fd = open(kLibPath, O_RDONLY);
        if (fd >= 0) {
            RadioLibraryHeader header = {};
            const bool ok = read_header(fd, &header);
            close(fd);
            if (ok) {
                s_ready = true;
                ESP_LOGI(kTag, "Library ready: %u builtin + %u local stations",
                         static_cast<unsigned>(header.builtin_count),
                         static_cast<unsigned>(header.local_count));
                return true;
            }
        }
    }

    // First boot (or stale layout): build a fresh file via tmp + atomic rename.
    RadioLibraryHeader header = {};
    header.magic = kLibMagic;
    header.version = kFormatVersion;
    header.local_count = 0;
    uint16_t running = 0;
    for (uint8_t cat = 1; cat < kRadioCategoryCount; ++cat) {
        header.cat_offset[cat] = running;
        uint16_t count = 0;
        for (unsigned i = 0; i < kBuiltinRadioCount; ++i) {
            if (kBuiltinRadioLibrary[i].category == cat && kBuiltinRadioLibrary[i].url[0]) ++count;
        }
        header.cat_count[cat] = count;
        running = static_cast<uint16_t>(running + count);
    }
    header.builtin_count = running;
    header.crc = struct_crc(header);

    // SPIFFS O_TRUNC does NOT reclaim old data pages (they linger as garbage
    // until GC). Always unlink any stale tmp file first so retries after a
    // power loss or error never accumulate ~150 KB of orphaned pages per pass
    // (which otherwise fills the 2 MB partition and triggers multi-second GC
    // inside a single write(), starving IDLE and tripping the task watchdog).
    unlink(kLibTmpPath);
    const int out = open(kLibTmpPath, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (out < 0) {
        ESP_LOGW(kTag, "Cannot create %s: errno=%d", kLibTmpPath, errno);
        return false;
    }
    bool ok = write_exact(out, &header, sizeof(header), 0);
    uint32_t written = 0;
    for (uint8_t cat = 1; cat < kRadioCategoryCount && ok; ++cat) {
        if (header.cat_offset[cat] != written) {
            ok = false;
            break;
        }
        for (unsigned i = 0; i < kBuiltinRadioCount && ok; ++i) {
            const RadioBuiltinEntry &entry = kBuiltinRadioLibrary[i];
            if (entry.category != cat || !entry.url || !entry.url[0]) continue;
            const RadioStation station = sanitize_station(
                entry.name, entry.description, entry.url, entry.frequency_decihz);
            const RadioLibraryRecord record = make_record(station, cat, false);
            ok = write_exact(out, &record, sizeof(record),
                             static_cast<off_t>(sizeof(RadioLibraryHeader) + written * sizeof(record)));
            ++written;
            if (written % 16 == 0) vTaskDelay(pdMS_TO_TICKS(1));
        }
    }
    if (!ok) ESP_LOGE(kTag, "Builtin library write failed: errno=%d", errno);
    if (ok && fsync(out) != 0) {
        ESP_LOGE(kTag, "Builtin library fsync failed: errno=%d", errno);
        ok = false;
    }
    close(out);
    LockGuard guard;
    if (ok) {
        // SPIFFS_rename() refuses to overwrite an existing destination
        // (SPIFFS_ERR_CONFLICTING_NAME -> errno=EIO=5). Every reader in this
        // module holds s_lock, so unlink + rename under s_lock is atomic to
        // readers while still allowing lock-free reads during the tmp build.
        unlink(kLibPath);
        if (rename(kLibTmpPath, kLibPath) != 0) {
            ESP_LOGE(kTag, "Builtin library rename failed: errno=%d", errno);
            ok = false;
        }
    }
    if (!ok) {
        ESP_LOGE(kTag, "Failed to install builtin radio library");
        unlink(kLibTmpPath);
        return false;
    }
    s_ready = true;
    s_version.fetch_add(1, std::memory_order_release);
    ESP_LOGI(kTag, "Imported %u builtin stations (%u.%u KB)",
             static_cast<unsigned>(header.builtin_count),
             static_cast<unsigned>((sizeof(RadioLibraryHeader) + running * sizeof(RadioLibraryRecord)) / 1024),
             static_cast<unsigned>(((sizeof(RadioLibraryHeader) + running * sizeof(RadioLibraryRecord)) % 1024) * 10 / 1024));
    return true;
}

std::size_t radio_library_category_count(uint8_t category) {
    if (category >= kRadioCategoryCount) return 0;
    LockGuard guard;
    return category_count_locked(category);
}

std::size_t radio_library_read_page(uint8_t category, std::size_t offset,
                                    RadioStation *out, std::size_t capacity,
                                    bool *out_favorite) {
    if (!out || capacity == 0 || category >= kRadioCategoryCount) return 0;
    LockGuard guard;

    std::size_t read_count = 0;
    if (category == kRadioCatFavorites) {
        if (!storage_mounted()) return 0;
        int fav_fd = open(kFavPath, O_RDONLY);
        if (fav_fd < 0) return 0;
        RadioFavoritesHeader header = {};
        if (load_favorites_header(fav_fd, &header) && offset < header.count) {
            const std::size_t n = std::min(capacity, static_cast<std::size_t>(header.count) - offset);
            if (read_exact(fav_fd, out, n * sizeof(RadioStation),
                           static_cast<off_t>(sizeof(RadioFavoritesHeader) + offset * sizeof(RadioStation)))) {
                for (std::size_t i = 0; i < n; ++i) {
                    out[i].name[sizeof(out[i].name) - 1] = '\0';
                    out[i].description[sizeof(out[i].description) - 1] = '\0';
                    out[i].url[sizeof(out[i].url) - 1] = '\0';
                    if (out_favorite) out_favorite[i] = true;
                }
                read_count = n;
            }
        }
        close(fav_fd);
        return read_count;
    }

    if (!s_ready || !storage_mounted()) return 0;
    int lib_fd = open(kLibPath, O_RDONLY);
    if (lib_fd < 0) return 0;
    RadioLibraryHeader header = {};
    if (!read_header(lib_fd, &header)) {
        close(lib_fd);
        return 0;
    }
    const std::size_t total = header.cat_count[category];
    if (offset >= total) {
        close(lib_fd);
        return 0;
    }
    const std::size_t n = std::min(capacity, total - offset);
    RadioLibraryRecord record = {};
    for (std::size_t i = 0; i < n; ++i) {
        const uint32_t record_index = header.cat_offset[category] + static_cast<uint32_t>(offset + i);
        if (!read_record(lib_fd, record_index, &record)) break;
        out[i] = record.station;
        ++read_count;
    }
    close(lib_fd);

    // Mark favorites in a single pass with only ONE file open at a time.
    // Previously each row re-read every favorite record (up to 48 SPIFFS reads
    // per refresh), while the storage partition only has max_files = 4.
    if (out_favorite) {
        for (std::size_t i = 0; i < read_count; ++i) out_favorite[i] = false;
        int fav_fd = open(kFavPath, O_RDONLY);
        if (fav_fd >= 0) {
            RadioFavoritesHeader fav_header = {};
            if (read_exact(fav_fd, &fav_header, sizeof(fav_header), 0) &&
                fav_header.magic == kFavMagic && fav_header.count <= kRadioMaxFavorites) {
                uint32_t hash = 2166136261u;
                bool ok = true;
                RadioStation fav = {};
                for (uint32_t f = 0; f < fav_header.count; ++f) {
                    if (!read_exact(fav_fd, &fav, sizeof(fav),
                                    static_cast<off_t>(sizeof(RadioFavoritesHeader) + f * sizeof(fav)))) {
                        ok = false;
                        break;
                    }
                    hash = fnv1a_update(hash, &fav, sizeof(fav));
                    for (std::size_t i = 0; i < read_count; ++i) {
                        if (!out_favorite[i] && same_station(fav, out[i])) out_favorite[i] = true;
                    }
                }
                if (!ok || hash != fav_header.crc) {
                    for (std::size_t i = 0; i < read_count; ++i) out_favorite[i] = false;
                }
            }
            close(fav_fd);
        }
    }
    return read_count;
}

bool radio_library_read_at(uint8_t category, std::size_t index,
                           RadioStation *out, bool *out_favorite) {
    return radio_library_read_page(category, index, out, 1, out_favorite) == 1;
}

std::size_t radio_library_favorite_count() {
    if (!storage_mounted()) return 0;
    LockGuard guard;
    return category_count_locked(kRadioCatFavorites);
}

bool radio_library_is_favorite(const RadioStation &station) {
    LockGuard guard;
    return is_favorite_locked(station);
}

bool radio_library_toggle_favorite(const RadioStation &station, bool *out_full, bool *out_error) {
    if (out_full) *out_full = false;
    if (out_error) *out_error = false;
    if ((!station.url[0] && !station.name[0]) || !storage_mounted()) {
        if (out_error) *out_error = true;
        return false;
    }
    LockGuard guard;

    int fd = open_favorites_rw();
    if (fd < 0) {
        ESP_LOGW(kTag, "Cannot open favorites: errno=%d", errno);
        if (out_error) *out_error = true;
        return false;
    }
    RadioFavoritesHeader header = {};
    load_favorites_header(fd, &header);

    RadioStation current = {};
    uint32_t found = header.count;
    for (uint32_t i = 0; i < header.count; ++i) {
        if (!read_exact(fd, &current, sizeof(current),
                        static_cast<off_t>(sizeof(RadioFavoritesHeader) + i * sizeof(current)))) {
            break;
        }
        if (same_station(current, station)) {
            found = i;
            break;
        }
    }

    bool now_favorite = false;
    bool ok = false;
    uint32_t new_count = header.count;
    if (found < header.count) {
        // Remove in place: shift the tail left by one fixed-size slot.
        for (uint32_t i = found; i + 1 < header.count; ++i) {
            if (!read_exact(fd, &current, sizeof(current),
                            static_cast<off_t>(sizeof(RadioFavoritesHeader) + (i + 1) * sizeof(current))) ||
                !write_exact(fd, &current, sizeof(current),
                             static_cast<off_t>(sizeof(RadioFavoritesHeader) + i * sizeof(current)))) {
                if (out_error) *out_error = true;
                close(fd);
                return false;
            }
        }
        current = {};
        if (!write_exact(fd, &current, sizeof(current),
                         static_cast<off_t>(sizeof(RadioFavoritesHeader) + (header.count - 1) * sizeof(current)))) {
            if (out_error) *out_error = true;
            close(fd);
            return false;
        }
        new_count = header.count - 1;
        ok = commit_favorites_header(fd, new_count);
        if (!ok && out_error) *out_error = true;
        now_favorite = false;
    } else if (header.count >= kRadioMaxFavorites) {
        if (out_full) *out_full = true;
        close(fd);
        return false;
    } else {
        const RadioStation clean = sanitize_station(
            station.name, station.description, station.url, station.frequency_decihz);
        new_count = header.count + 1;
        ok = true;
        // SPIFFS_lseek() rejects offsets beyond the current file size with
        // SPIFFS_ERR_END_OF_OBJECT (EIO). A newly created (or truncated) file
        // is 0 bytes, so write the 12-byte header placeholder FIRST to extend
        // the file before seeking to offset 12 for the station record.
        if (header.count == 0) {
            RadioFavoritesHeader placeholder = {};
            placeholder.magic = kFavMagic;
            ok = write_exact(fd, &placeholder, sizeof(placeholder), 0);
        }
        if (ok) {
            ok = write_exact(fd, &clean, sizeof(clean),
                             static_cast<off_t>(sizeof(RadioFavoritesHeader) + header.count * sizeof(clean))) &&
                 commit_favorites_header(fd, new_count);
        }
        if (!ok) {
            ESP_LOGW(kTag, "Favorite write failed: errno=%d", errno);
            if (out_error) *out_error = true;
        }
        now_favorite = ok;
    }
    close(fd);
    if (ok) {
        s_version.fetch_add(1, std::memory_order_release);
        ESP_LOGI(kTag, "%s '%s' (favorites=%u)", now_favorite ? "Added" : "Removed",
                 station.name, static_cast<unsigned>(new_count));
    }
    return now_favorite;
}

std::size_t radio_library_read_favorites(RadioStation *out, std::size_t capacity) {
    return radio_library_read_page(kRadioCatFavorites, 0, out, capacity, nullptr);
}

bool radio_library_is_builtin_local_url(const char *url) {
    if (!url || !url[0]) return false;
    for (std::size_t i = 0; i < kBuiltinRadioCount; ++i) {
        const uint8_t cat = kBuiltinRadioLibrary[i].category;
        if ((cat == kRadioCatLocalCity || cat == kRadioCatLocalProvince) &&
            std::strcmp(kBuiltinRadioLibrary[i].url, url) == 0) {
            return true;
        }
    }
    return false;
}

bool radio_library_update_local(const RadioStation *city, std::size_t city_count,
                                const RadioStation *province, std::size_t province_count) {
    if ((!city || city_count == 0) && (!province || province_count == 0)) return false;
    if (!storage_mounted()) return false;
    city_count = std::min(city_count, kRadioMaxDynamicLocal);
    province_count = std::min(province_count, kRadioMaxDynamicLocal);
    const std::size_t count = city_count + province_count;
    if (!radio_library_ensure_ready()) return false;

    // WriteGuard keeps kLibPath stable (no concurrent rename) while allowing
    // UI readers on s_lock to keep reading the old file during the copy.
    WriteGuard write_guard;
    RadioLibraryHeader old_header = {};
    int old_fd = -1;
    {
        LockGuard guard;
        old_fd = open(kLibPath, O_RDONLY);
        if (old_fd < 0 || !read_header(old_fd, &old_header)) {
            if (old_fd >= 0) close(old_fd);
            return false;
        }
        if (old_header.local_count == count) {
            bool identical = true;
            for (std::size_t i = 0; i < count && identical; ++i) {
                RadioLibraryRecord record = {};
                identical = read_record(old_fd, static_cast<uint32_t>(i), &record) &&
                            same_station(record.station,
                                         i < city_count ? city[i] : province[i - city_count]);
            }
            if (identical) {
                close(old_fd);
                return true;
            }
        }
    }

    // Build the new file: dynamic city slice + dynamic province slice + builtin slices.
    RadioLibraryHeader header = {};
    header.magic = kLibMagic;
    header.version = kFormatVersion;
    header.local_count = static_cast<uint16_t>(count);
    header.builtin_count = old_header.builtin_count;
    for (uint8_t cat = 1; cat < kRadioCategoryCount; ++cat) {
        header.cat_count[cat] = old_header.cat_count[cat];
        // Category 1 (city) starts at record 0; category 2 (province) starts
        // right after the dynamic city slice; everything else shifts by the
        // delta between the old and new dynamic prefix sizes.
        if (cat == kRadioCatLocalCity) {
            header.cat_offset[cat] = 0;
        } else if (cat == kRadioCatLocalProvince) {
            header.cat_offset[cat] = static_cast<uint16_t>(city_count);
        } else {
            header.cat_offset[cat] = static_cast<uint16_t>(
                old_header.cat_offset[cat] - old_header.local_count + count);
        }
    }
    header.cat_count[kRadioCatLocalCity] = static_cast<uint16_t>(
        old_header.cat_count[kRadioCatLocalCity] - old_header.local_count + city_count);
    header.cat_count[kRadioCatLocalProvince] = static_cast<uint16_t>(
        old_header.cat_count[kRadioCatLocalProvince] + province_count);
    header.crc = struct_crc(header);

    // See ensure_ready(): never O_TRUNC an existing SPIFFS tmp file.
    unlink(kLibTmpPath);
    const int out = open(kLibTmpPath, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (out < 0) {
        close(old_fd);
        return false;
    }
    bool ok = write_exact(out, &header, sizeof(header), 0);
    std::size_t dyn_index = 0;
    for (std::size_t i = 0; i < city_count && ok; ++i, ++dyn_index) {
        const RadioStation clean = sanitize_station(
            city[i].name, city[i].description, city[i].url, city[i].frequency_decihz);
        const RadioLibraryRecord record = make_record(clean, kRadioCatLocalCity, true);
        ok = write_exact(out, &record, sizeof(record),
                         static_cast<off_t>(sizeof(RadioLibraryHeader) + dyn_index * sizeof(record)));
    }
    for (std::size_t i = 0; i < province_count && ok; ++i, ++dyn_index) {
        const RadioStation clean = sanitize_station(
            province[i].name, province[i].description, province[i].url, province[i].frequency_decihz);
        const RadioLibraryRecord record = make_record(clean, kRadioCatLocalProvince, true);
        ok = write_exact(out, &record, sizeof(record),
                         static_cast<off_t>(sizeof(RadioLibraryHeader) + dyn_index * sizeof(record)));
    }
    if (ok && header.builtin_count > 0) {
        // Builtin records are byte-identical contiguous fixed-size entries:
        // copy them in 1 KiB blocks instead of 355 separate 428 B read/write
        // pairs, and yield periodically so LVGL/monitor tasks never starve.
        uint8_t chunk[1024];
        std::size_t remaining = static_cast<std::size_t>(header.builtin_count) * sizeof(RadioLibraryRecord);
        off_t src = static_cast<off_t>(sizeof(RadioLibraryHeader) +
                                       static_cast<std::size_t>(old_header.local_count) * sizeof(RadioLibraryRecord));
        off_t dst = static_cast<off_t>(sizeof(RadioLibraryHeader) +
                                       static_cast<std::size_t>(count) * sizeof(RadioLibraryRecord));
        unsigned blocks = 0;
        while (remaining > 0 && ok) {
            const std::size_t n = std::min(remaining, sizeof(chunk));
            ok = read_exact(old_fd, chunk, n, src) && write_exact(out, chunk, n, dst);
            src += static_cast<off_t>(n);
            dst += static_cast<off_t>(n);
            remaining -= n;
            if (++blocks % 8 == 0) vTaskDelay(pdMS_TO_TICKS(1));
        }
    }
    if (ok) ok = fsync(out) == 0;
    close(out);
    close(old_fd);
    {
        LockGuard guard;
        if (!ok) {
            unlink(kLibTmpPath);
            return false;
        }
        // SPIFFS_rename() fails with EIO if kLibPath already exists.
        unlink(kLibPath);
        if (rename(kLibTmpPath, kLibPath) != 0) {
            ESP_LOGW(kTag, "Local library rename failed: errno=%d", errno);
            unlink(kLibTmpPath);
            return false;
        }
        s_ready = true;
    }
    s_version.fetch_add(1, std::memory_order_release);
    ESP_LOGI(kTag, "Updated dynamic local stations: city=%u province=%u",
             static_cast<unsigned>(city_count), static_cast<unsigned>(province_count));
    return true;
}
