# 成员 C 网络通信与成绩存储模块复核与修复报告

> 复核基线：`up3idedown/MazeBattleSystem` `main` @ `af083f2d`（v1.1.0）
> 复核范围：`modules/member_c_net_store/`（`Message` / `GameServer` / `NetClient` / `RecordStore`）
> 复核日期：2026-12-25

## 一、结论

成员 C 的主流程（协议编解码、TCP 联机、并发判胜、心跳重连、成绩持久化与 Top 10）功能完整，
[`隐患排查报告_里程碑2_member_c.md`](./隐患排查报告_里程碑2_member_c.md) 中提出的 9 项问题均已确认修复。
本轮复核进一步发现并修复了 4 个与**连接生命周期**和**竞速房间状态机**相关的问题，其中 2 个在高并发/异常断线场景下可以稳定复现。
对应修复已补充到 `demo_net_cli.exe` 的自动化回归用例（第 6、7 节）。

## 二、里程碑 2 隐患整改复核

| 原编号 | 复核结果 | 当前代码位置/依据 |
| :--- | :--- | :--- |
| #1 Waiting 阶段心跳超时释放槽位 | 已修复 | `GameServer::monitorLoop()`：非 Racing 阶段超时后置 `occupied=false` |
| #2 Finished 后一人退出、新玩家加入可重开 | 已修复 | `GameServer::processMessage()` 中 `LOGIN` 对 `Finished` 房间做状态复位，并由回归用例覆盖 |
| #3 已登录连接禁止重复 `RECONNECT` | 已修复 | `processMessage()` 中 `boundPlayerId != 0` 分支 |
| #4 工作线程改为可回收 | 已修复 | `reapFinishedWorkers()` + `WorkerEntry::done` |
| #5 `stop()` 与 `acceptLoop()` 的监听 socket 竞态 | 已修复 | `stop()` 先关监听 socket 并 join accept 线程，再置 `listenSock_=-1` |
| #6 `POS` / `FINISH` 校验房间阶段和地图边界 | 已修复 | `POS` 校验 `Racing` 与 `map_.isWalkable()`，`FINISH` 仅 `Racing` 阶段有效 |
| #7 `RecordStore::append()` 失败路径与 NaN 校验 | 已修复 | 先写盘成功再入内存，校验 `isfinite` 与负值，`file_size` 使用 `error_code` |
| #8 `NetClient::recvLoop()` 退出时关闭 socket | 已修复 | recv 退出路径统一关闭并重置 `sock_` |
| #9 MSVC 头文件包含顺序 | 已修复 | `SocketInit.h` 在 `winsock2.h` 前定义 `WIN32_LEAN_AND_MEAN` |

## 三、本轮发现与修复

### 1. [高] 存在未登录 TCP 连接时 `GameServer::stop()` 永久阻塞

- **位置**：`GameServer::stop()`、`GameServer::handleClient()`
- **现象**：客户端建立 TCP 连接但不发送 `LOGIN` 时，工作线程阻塞在阻塞式 `recv()` 上。`stop()` 只关闭了 `slots_[0..1]` 中已登录玩家的 socket，未登录连接不在槽位内，因此工作线程永远无法被唤醒。`stop()` 最后 `join()` 工作线程时会无限挂起，服务端无法优雅退出，析构也无法完成。
- **修复**：
  - 新增 `clientSocks_` 连接登记表（`clientsMutex_` 保护），在 `accept()` 后、创建工作线程前登记每一个已接入 socket。
  - `stop()` 对登记表中全部连接执行 `shutdown()`，唤醒阻塞中的 `recv()` / `send()`；工作线程退出时自行关闭并注销。
- **回归用例**：`demo_net_cli` 第 7 节“未登录连接下的服务端优雅停机测试”，带 5 秒看门狗，避免旧实现把测试进程挂死。
- **修复前/后实测**：修复前看门狗 3 秒触发并输出 `STOP_HUNG`；修复后 `stop()` 正常返回。

### 2. [高] 竞速房间清空后停留在 `Racing`，新玩家永远等不到 `START`

- **位置**：`GameServer::monitorLoop()`、`GameServer::processMessage()`（`LOGIN`）
- **现象**：
  1. 双方在 `Racing` 阶段同时异常断线，断线宽限期结束后 `monitorLoop()` 只是把两个槽位 `occupied=false`，房间状态仍为 `Racing`；
  2. 之后新玩家可以成功 `LOGIN`，但因为房间不是 `Waiting`，双方 `MAP_REQ` 后服务端不会广播 `START`，房间只能靠重启服务端恢复；
  3. 竞速中一方主动退出留下空槽位时，新玩家还能直接补位进入一个没有 `START` 的半局。
- **修复**：
  - `monitorLoop()` 在所有槽位都无人时调用 `resetRoomLocked()`，无论此前是 `Racing` 还是 `Finished`；
  - `LOGIN` 在 `Racing` 且有玩家占用槽位时直接返回 `ERROR: 竞速进行中，无法加入房间`；
  - `Racing` 且槽位全空时先兜底复位为 `Waiting`，再分配槽位。
- **回归用例**：`demo_net_cli` 第 6 节“竞速房间中途补位拦截与空房间复位测试”。

### 3. [中] `stop()` / `monitorLoop()` 与工作线程重复 `close` 同一 socket 句柄

- **位置**：`GameServer::stop()`、`GameServer::monitorLoop()`、`GameServer::handleClient()`
- **现象**：心跳超时或停机时，巡检线程/主线程关闭连接句柄，随后工作线程退出路径又对同一个 `clientSock` 调用 `closeSocketSafe()`。两次 `close` 之间句柄可能已被系统复用给新连接，第二次关闭会误关新连接，属于典型的跨线程句柄生命周期问题。
- **修复**：
  - 明确**socket 句柄由创建工作线程独占关闭**：`stop()` 与 `monitorLoop()` 只 `shutdown` 唤醒阻塞调用，不再 `close`；
  - 工作线程先从 `clientSocks_` 注销，再执行 `close`；
  - `SocketInit.h` 新增 `shutdownRawSocket()`，`closeRawSocket()` 复用它。

### 4. [中] `Finished` 房间的 `LOGIN` 在校验前就修改了房间状态

- **位置**：`GameServer::processMessage()`（`LOGIN`）
- **现象**：旧逻辑先执行“上一局结束后复位房间”，再做昵称重复与房间满员校验。于是：
  - 两名玩家仍在线的 `Finished` 房间收到第三人 `LOGIN` 时，会先把房间改成 `Waiting`、清掉两名在线玩家的 `mapReady`，然后才以“房间已满”拒绝第三人；
  - 一人仍在线时，用在线玩家昵称发起的重复登录也会把在线玩家状态重置后才发现昵称冲突。
- **修复**：把仅依赖当前房间状态的校验（在线重名、`Finished` 双人在线满员）前移；全部通过后才执行 `Finished -> Waiting` 复位与槽位分配。

## 四、自动化验证

在 Windows + Visual Studio 2022（MSVC 14.44，`/std:c++17 /W4 /utf-8`）下编译并运行：

```text
[PASS] Message 编解码、防注入清洗与坏报文拦截全部通过
[PASS] RecordStore 写入 12 条 -> 重启重读 -> Top 10 排序及种子记录正确
[PASS] RecordStore 拒绝 NaN/非法成绩校验通过
[PASS] 重名在线登录成功拦截
[PASS] 双端登录、MAP_DATA 下发与 START 同步开赛通过
[PASS] PING/PONG 心跳响应通过
[PASS] POS 实时坐标同步通过
[PASS] 已登录连接非法 RECONNECT 拦截通过
[PASS] 竞速中异常断线 -> RECONNECT 状态恢复通过
[PASS] 并发 FINISH 权威判胜唯一性通过
[PASS] Finished 后新玩家加入重置房间并成功触发新一局 START
[PASS] Waiting 阶段心跳超时自动释放槽位通过
[PASS] 竞速中空槽位拒绝补位通过
[PASS] 双方离场后房间自动复位并成功开启新对局
[PASS] 未登录连接存在时 stop() 正常返回，工作线程全部回收
```

在本地连续运行 5 次，均通过全部 15 个 `[PASS]` 断言、0 个 `[FAIL]`。

复现对照（修复前后，使用独立复现程序；修复后相关场景已合并进第 6、7 节回归用例）：

| 场景 | 修复前 | 修复后 |
| :--- | :--- | :--- |
| 存在未登录连接时调用 `stop()` | `STOP_HUNG`（看门狗强制退出） | `STOP_OK` |
| 双方断线后新开一局 | `START_COUNT=0` | `START_COUNT=2` |

## 五、后续建议（本次未改动）

1. `RecordStore::load()` 开头的 `std::filesystem::exists(fsPath)` 未传 `error_code`，遇到无权限目录可能抛异常；建议与其他文件系统调用一样使用 `error_code` 版本，保证异常输入下仍返回 `errMsg` 而非抛出。
2. `NetClient::disconnect()` 允许从回调线程调用（已避免自 join），但若在回调中紧接着再次 `connectTo()`，旧接收线程对象仍处于 joinable 状态，存在 `std::terminate` 风险；建议在 API 注释中明确“回调内不得重入连接”，或后续用按连接 ID 管理的线程对象消解。
3. 服务端在 `Finished` 房间仅有一名原玩家在线、新玩家加入时会复位并等待双方重新 `MAP_REQ`，但服务端目前没有额外消息通知仍在线的旧玩家；前端若未提供“再来一局”入口，联机重开体验需要在集成层继续补齐。
