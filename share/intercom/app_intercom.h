#pragma once

#include <cstdint>
#include "apps/app_base.h"

// 对讲机应用（2026-12-13）：公网聊天室 + PTT 半双工。
// 服务器 = UDP relay（地址见 intercom_proto.h 的 INTERCOM_SERVER_HOST/PORT）。
extern const passport_app_t g_intercom_app;

namespace intercom_app {
// 由电源任务周期调用（input_task 上下文，不持 LVGL 锁，熄屏也执行）：
//   房间内 30min 无动静 → 关 Codec + Wi-Fi 降档（仍收呼叫）；2h 无动静 → 退房退首页；
//   未进房（菜单/列表/输码）5min 无操作 → 退首页释放音频工作区。
void power_tick(int64_t now_us, int64_t last_activity_us);
}  // namespace intercom_app
