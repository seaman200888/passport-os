# 对讲机（Intercom）UDP Relay 协议说明

设备端源码在 `../intercom/`。设备通过 UDP 连接一台自建的 relay 服务器：房间里的人
互相转发 **Opus 音频帧**，并靠 relay 仲裁「同一时刻只有一个人讲话」（PTT）。

> 本仓库 **不包含** 任何线上服务器地址。`INTERCOM_SERVER_HOST` 默认留空，需要开发者
> 自己部署一台 relay，并在编译时通过宏指定地址/端口：
>
> ```cmake
> # 在 main/CMakeLists.txt 的 target_compile_definitions 里（或 add_compile_definitions）
> add_compile_definitions(INTERCOM_SERVER_HOST="relay.example.com" INTERCOM_SERVER_PORT=34500)
> ```
>
> 不配置时设备能正常进对讲机界面，但连接服务器会失败（DNS 解析失败）。

## 帧格式（UDP，小端）

```
偏移  长度  说明
0     2     magic = 0x5A 0x59
2     1     type
3     1     version = 1
4     4     roomId   (uint32 LE)
8     4     seq      (uint32 LE)
12    6     deviceId (MAC 后 6 字节)
18    2     reserved
20    2     payloadLen (uint16 LE)
22+   N     payload
```

## 设备 → 服务器

| 类型 | 名称 | payload | 响应 |
|---|---|---|---|
| 0x01 | CREATE | 房间密码（可空） | 0x81 CREATE_OK(`"房号:1:has_pwd"`) / 0x82 ERR |
| 0x02 | JOIN | `"房间号"` 或 `"房间号:密码"` | 0x83 JOIN_OK(`"房号:is_owner:has_pwd"`) / 0x82 ERR |
| 0x03 | LEAVE | 空（正常退出） | 0x84 LEAVE_OK |
| 0x04 | PTT_ON | 空 | 0x86 PTT_GRANTED / 0x87 PTT_BUSY |
| 0x05 | PTT_OFF | 空 | 向全房广播 0x88 TALK_END |
| 0x06 | AUDIO | Opus 帧 | 转发给房间其他成员 |
| 0x07 | HEARTBEAT | 空 | 0x89 PONG |
| 0x08 | QUERY_PUBLIC | 空 | 0x8C PUBLIC_LIST(`"房号:人数,..."`) |
| 0x09 | MY_ROOMS | 空 | 0x8D MY_ROOMS_LIST(`"房号:人数:has_pwd,..."`) |
| 0x0A | SET_NAME | 工牌昵称（UTF-8，≤27B） | 无响应，服务器记住昵称 |
| 0x0B | SET_PASSWORD | 6 位数字或空串（取消） | 0x8F PWD_OK / 0x82 ERR（仅房主） |
| 0x0C | QUERY_MEMBERS | 十进制 offset（空=0） | 0x8E MEMBER_LIST |

## 服务器 → 设备

| 类型 | 名称 | payload |
|---|---|---|
| 0x81 | CREATE_OK | `"房号:is_owner:has_pwd"` |
| 0x82 | ERR | 错误说明 |
| 0x83 | JOIN_OK | `"房号:is_owner:has_pwd"` |
| 0x84 | LEAVE_OK | 空 |
| 0x85 | KICKED | 原因 |
| 0x86 / 0x87 | PTT_GRANTED / PTT_BUSY | 空 / 占用者短 ID（8hex） |
| 0x88 | TALK_END | 结束讲话者短 ID |
| 0x89 | PONG | 空 |
| 0x8A | TALK_START | `"讲话者短ID(8hex)[|昵称]"` |
| 0x8B | MEMBERS | `"count,SHORTID[|昵称],..."` |
| 0x8C | PUBLIC_LIST | `"房号:人数,..."` |
| 0x8D | MY_ROOMS_LIST | `"房号:人数:has_pwd,..."` |
| 0x8E | MEMBER_LIST | `"total,offset,is_owner,SHORTID[|昵称],..."`（每页 8 人） |
| 0x8F | PWD_OK | `"1"` / `"0"` |

## 要自建 relay 的要点

1. **房间**：`CREATE` 分配 6 位随机房号（每设备最多 2 个常驻房间）；公共房
   `666666 / 888888 / 999999` 常驻、无密码、不可改密。
2. **音频转发**：收到 `AUDIO(0x06)` 原样转给同房间除发送者外的所有成员。
3. **PTT 仲裁**：同一时刻仅 1 人可讲；`PTT_ON` 时若已有人在讲回 `PTT_BUSY`（带占用者短 ID），
   否则回 `PTT_GRANTED` 并向全房广播 `TALK_START`；`PTT_OFF` 或超时后广播 `TALK_END`。
4. **成员广播**：`MEMBERS` 可做 300ms 合并节流避免全员风暴。
5. **昵称**：`SET_NAME` 后，`TALK_START`/`PTT_BUSY` 里附上 `|昵称`。
6. **心跳**：服务器可按 `HEARTBEAT` 清理长时间无心跳的成员。
