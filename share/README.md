# 收音机（Radio）与对讲机（Intercom）源码共享

本分支（`share-radio-intercom`）只共享两个 app 的**设备端源码**，基于 FoloToy AI Passport
（ESP-IDF + LVGL）。上游 `main` 是 Passport OS 的原始主线，不受影响。

| 目录 | 内容 |
|---|---|
| `radio/` | 城市收音机：27 个文件（`app_radio`、`radio_player`、`radio_ui`、`radio_source`、`radio_library`、`radio_catalog` 等）+ 369 台内置电台库数据 `radio_library_data.h`（18 分类，含外语台） |
| `intercom/` | 对讲机：9 个文件（`app_intercom`、`intercom_proto`、`intercom_audio`、`intercom_room`、`intercom_ptt`、`intercom_names` 等） |
| `docs/intercom-relay-protocol.md` | 对讲机 UDP relay 协议说明（自建服务器用） |

## 用了哪些公共件（必须存在）

两个 app 依赖宿主工程的这些模块（Passport OS 原仓自带，无需移植代码）：

- **bsp**：`bsp_audio.h`、`bsp_display.h`、`bsp_button.h`、`bsp_battery.h`
- **audio_workspace.h**：音频工作区内存池（`audio_workspace::Owner`）
- **ui_pixel.h / ui/pixel_scene.h**：240×320 像素风 UI 工具
- **launcher**：`app_registry.h`、`settings.h`、`app_base.h`（`passport_app_t` 生命周期）
- **wifi_manager.h`**、`speaker_dsp.h`（收音机）
- **字体**：`app_fonts.h`（收音机）、`fonts/buddy_font_16.c` 等
- **第三方**：LVGL 9、cJSON、`esp_http_client`、`esp_crt_bundle`、`esp_audio_simple_dec`（收音机 AAC/MP3）、Opus（对讲机）

## 怎么接进一个 Passport 工程

### 收音机

1. 把 `radio/` 拷到 `main/apps/radio/`。
2. 在 `main/CMakeLists.txt` 的 `SRC_DIRS` 加入：
   `apps/radio/app_radio.cc`、`radio_catalog.cc`、`radio_display_settings.cc`、
   `radio_library.cc`、`radio_player.cc`、`radio_source.cc`、`radio_sleep_timer.cc`、`radio_ui.cc`
   并在 `INCLUDE_DIRS` 加 `apps/radio`。
3. 在 `app_registry.cc` 里 `extern const passport_app_t g_radio_app;` 并加入 app 表。
4. 内置电台库首次启动自动写到 SPIFFS（`/storage/radio_lib_v1.bin`）；电台数据在
   `radio_library_data.h`（v3 格式，18 分类，369 台）。

### 对讲机

1. 把 `intercom/` 拷到 `main/apps/intercom/`。
2. 在 `main/CMakeLists.txt` 的 `SRC_DIRS` 加入：
   `apps/intercom/app_intercom.cc`、`intercom_audio.cc`、`intercom_proto.cc`
   并在 `INCLUDE_DIRS` 加 `apps/intercom`。
3. 在 `app_registry.cc` 里 `extern const passport_app_t g_intercom_app;` 并加入 app 表。
4. **配服务器**（不含任何现成服务器地址）：
   ```cmake
   add_compile_definitions(INTERCOM_SERVER_HOST="relay.example.com" INTERCOM_SERVER_PORT=34500)
   ```
   不配置时界面能进，但连接会失败（DNS 解析失败）。
5. 需要一台 UDP relay 服务端：协议见 `docs/intercom-relay-protocol.md`
   （房间、PTT 仲裁、音频转发、成员列表都有说明）。

## 按键操作

- **收音机**：双击上键打开电台库（上下选台、长按上下加速连滚、短按确定播放、长按确定关库续听）；
  双击下键收藏/取消当前台（最多 8 个）。
- **对讲机**：长按上键讲话、松手收听；短按上下调音量；长按下键看成员；
  短按确定开菜单（房主可改密）；长按确定退出房间。
