#pragma once

// 对讲机 UDP 协议客户端（relay 协议，2026-12-13 与 .local/intercom/relay.js 对齐）。
//
// 帧头 22 字节（小端）：magic(2)=0x5A59 + type(1) + version(1)=1 + roomId(4 LE)
// + seq(4 LE) + deviceId(6B，MAC 后 6 字节) + reserved(2) + payloadLen(2 LE) + payload。
//
// 设备 -> 服务器：
//   0x01 CREATE  payload=房间密码(固定6位数字,可空) -> 0x81 CREATE_OK("房号:1:has_pwd") / 0x82 ERR
//   0x02 JOIN    payload="房间号"或"房间号:密码" -> 0x83 JOIN_OK("房号:is_owner:has_pwd") / 0x82 ERR
//   0x03 LEAVE   payload=空=正常退出(设备端已取消解散) -> 0x84 LEAVE_OK / 0x85 KICKED
//   0x04 PTT_ON                                  -> 0x86 PTT_GRANTED / 0x87 PTT_BUSY
//   0x05 PTT_OFF                                 -> 广播 0x88 TALK_END
//   0x06 AUDIO   payload=opus 帧                 -> 转发给房间其他成员
//   0x07 HEARTBEAT                               -> 0x89 PONG
//   0x08 QUERY_PUBLIC                            -> 0x8C PUBLIC_LIST("房号:人数,...")
//   0x09 MY_ROOMS                                -> 0x8D MY_ROOMS_LIST("房号:人数:has_pwd,...")
//   0x0A SET_NAME  payload=工牌昵称(UTF-8,≤27B)   -> 服务器记住本机昵称，供 TALK_START/PTT_BUSY 广播
//   0x0B SET_PASSWORD payload=固定6位数字或空串(取消) -> 0x8F PWD_OK("1"/"0") / 0x82 ERR（仅房主）
//   0x0C QUERY_MEMBERS payload=十进制偏移(空=0)     -> 0x8E MEMBER_LIST("total,offset,is_owner,SHORTID[|昵称],...")
// 服务器 -> 设备：
//   0x8A TALK_START payload="讲话者短ID(8hex)[|昵称]"   0x8B MEMBERS payload="count,SHORTID[|昵称]"
//   0x85 KICKED payload=原因

#include <cstdint>
#include <cstddef>

namespace intercom {

// 对讲机 relay 服务器（自建主机 / 端口）：请用自己的 relay 地址覆盖这两个宏，
// 例如在 CMakeLists.txt 里加：
//   add_compile_definitions(INTERCOM_SERVER_HOST="relay.example.com" INTERCOM_SERVER_PORT=34500)
// 协议见本文件头部的帧类型说明；参考服务端实现思路见 share/docs/intercom-relay-protocol.md。
#ifndef INTERCOM_SERVER_HOST
#define INTERCOM_SERVER_HOST ""   // 默认留空：未配置时无法连接任何服务器
#endif
#ifndef INTERCOM_SERVER_PORT
#define INTERCOM_SERVER_PORT 34500
#endif

constexpr char kServerHost[] = INTERCOM_SERVER_HOST;
constexpr uint16_t kServerPort = INTERCOM_SERVER_PORT;

// 帧类型
enum : uint8_t {
    T_CREATE = 0x01,
    T_JOIN = 0x02,
    T_LEAVE = 0x03,
    T_PTT_ON = 0x04,
    T_PTT_OFF = 0x05,
    T_AUDIO = 0x06,
    T_HEARTBEAT = 0x07,
    T_QUERY_PUBLIC = 0x08,
    T_MY_ROOMS = 0x09,
    T_SET_NAME = 0x0A,
    T_SET_PASSWORD = 0x0B,
    T_QUERY_MEMBERS = 0x0C,

    T_CREATE_OK = 0x81,
    T_ERR = 0x82,
    T_JOIN_OK = 0x83,
    T_LEAVE_OK = 0x84,
    T_KICKED = 0x85,
    T_PTT_GRANTED = 0x86,
    T_PTT_BUSY = 0x87,
    T_TALK_END = 0x88,
    T_PONG = 0x89,
    T_TALK_START = 0x8A,
    T_MEMBERS = 0x8B,
    T_PUBLIC_LIST = 0x8C,
    T_MY_ROOMS_LIST = 0x8D,
    T_MEMBER_LIST = 0x8E,
    T_PWD_OK = 0x8F,
};

constexpr size_t kHeaderLen = 22;
constexpr size_t kMaxPayload = 600;

// 设备身份：MAC 后 6 字节（二进制）。由 NetInit 填充。
extern uint8_t g_device_id[6];

// 收到服务器帧的回调（在 net 任务上下文调用；回调内 UI 需自行加 lvgl 锁）。
// type=0 表示连接层事件：payload = "dns-fail" / "down"（35s 无任何服务器包）。
using EventHandler = void (*)(uint8_t type, uint32_t room_id,
                              const uint8_t *payload, size_t len);
void SetEventHandler(EventHandler fn);

// 建 socket + DNS 解析（阻塞可达数秒，仅 app 启动时调用）。
bool NetInit();
void NetDeinit();
// 常驻网络任务：收包循环 + 10s 心跳。由 app 的 start() 创建。
void NetTask(void *arg);
bool NetRunning();

// 发帧（线程安全，任意任务可调）。seq 自动递增。
bool Send(uint8_t type, uint32_t room_id, const uint8_t *payload = nullptr, size_t len = 0);

// 本机对讲机昵称（取首页工牌档案姓名，固定缓冲无堆分配）。
// NetTask 启动时自动上报一次；进房成功后可再调 SendSelfName() 补报（防服务器重启丢状态）。
void SetSelfName(const char *name);
const char *GetSelfName();
bool SendSelfName();

// 心跳间隔与掉线判定（毫秒）
constexpr uint32_t kHeartbeatMs = 10000;
constexpr uint32_t kDownMs = 40000;

// 距上次收到服务器包的时间（毫秒）；由 app 判断掉线。
int64_t LastRxAgeMs();

} // namespace intercom
