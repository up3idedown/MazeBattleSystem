#include "net_store/GameServer.h"

#include <chrono>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <utility>

#include "SocketInit.h"

namespace maze {

namespace {

std::string formatDouble2(double v) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(2) << v;
    return oss.str();
}

long long currentEpochMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

}  // namespace

GameServer::GameServer() {
    resetRoomLocked();
}

GameServer::~GameServer() {
    stop();
}

void GameServer::setTimeouts(int heartbeatTimeoutSec, int reconnectGraceSec) {
    std::lock_guard<std::mutex> lock(roomMutex_);
    heartbeatTimeoutSec_ = (heartbeatTimeoutSec > 0) ? heartbeatTimeoutSec : 10;
    reconnectGraceSec_ = (reconnectGraceSec > 0) ? reconnectGraceSec : 30;
}

void GameServer::setMazeMap(const MazeMap& map) {
    std::lock_guard<std::mutex> lock(roomMutex_);
    map_ = map;
    mapFlat_ = map_.toFlatString();
}

void GameServer::resetRoomLocked() {
    roomState_ = RoomState::Waiting;
    winnerId_ = 0;
    for (int i = 0; i < 2; ++i) {
        slots_[i] = PlayerSlot{};
        slots_[i].id = i + 1;
        slots_[i].sock = -1;
        if (map_.isValid()) {
            slots_[i].row = map_.start().row;
            slots_[i].col = map_.start().col;
        }
    }
}

bool GameServer::sendMessageToSock(intptr_t sock, const Message& msg) {
    if (sock < 0) return false;
    return net_detail::sendAllRaw(sock, msg.encode());
}

void GameServer::closeSocketSafe(intptr_t sock) {
    net_detail::closeRawSocket(sock);
}

bool GameServer::start(uint16_t port, const std::string& mapFilePath, std::string& errMsg) {
    if (running_.load()) {
        errMsg = "服务端已在运行中";
        return false;
    }

    if (!net_detail::ensureSocketRuntime()) {
        errMsg = "初始化 WinSock2 网络库失败";
        return false;
    }

    if (!mapFilePath.empty()) {
        MazeMap loaded;
        if (!loaded.loadFromFile(mapFilePath, errMsg)) {
            return false;
        }
        setMazeMap(loaded);
    }

    if (!map_.isValid()) {
        errMsg = "服务端启动前未加载有效迷宫地图";
        return false;
    }

#ifdef _WIN32
    SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        errMsg = "创建监听 socket 失败";
        return false;
    }
#else
    int s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) {
        errMsg = "创建监听 socket 失败";
        return false;
    }
#endif

    int reuse = 1;
    ::setsockopt(s, SOL_SOCKET, SO_REUSEADDR,
                 reinterpret_cast<const char*>(&reuse), sizeof(reuse));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);

    if (::bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        closeSocketSafe(static_cast<intptr_t>(s));
        errMsg = "绑定端口 " + std::to_string(port) + " 失败（可能已被占用）";
        return false;
    }

    if (::listen(s, 8) != 0) {
        closeSocketSafe(static_cast<intptr_t>(s));
        errMsg = "监听端口失败";
        return false;
    }

    // 获取实际绑定端口（支持传 0 自动分配空闲端口）
    sockaddr_in boundAddr{};
#ifdef _WIN32
    int addrLen = sizeof(boundAddr);
#else
    socklen_t addrLen = sizeof(boundAddr);
#endif
    if (::getsockname(s, reinterpret_cast<sockaddr*>(&boundAddr), &addrLen) == 0) {
        boundPort_.store(ntohs(boundAddr.sin_port));
    } else {
        boundPort_.store(port);
    }

    {
        std::lock_guard<std::mutex> lock(roomMutex_);
        resetRoomLocked();
    }

    listenSock_.store(static_cast<intptr_t>(s));
    running_.store(true);

    acceptThread_ = std::thread(&GameServer::acceptLoop, this);
    monitorThread_ = std::thread(&GameServer::monitorLoop, this);
    return true;
}

void GameServer::reapFinishedWorkers() {
    std::vector<std::thread> finished;
    {
        std::lock_guard<std::mutex> lock(workersMutex_);
        auto it = workerThreads_.begin();
        while (it != workerThreads_.end()) {
            if (it->done && it->done->load()) {
                finished.push_back(std::move(it->thread));
                it = workerThreads_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& t : finished) {
        if (t.joinable()) {
            t.join();
        }
    }
}

void GameServer::stop() {
    if (!running_.exchange(false)) {
        return;
    }

    // 先关闭监听 socket 唤醒 acceptLoop，等 acceptThread_ 退出后再将 listenSock_ 置 -1（防 FD_SET(-1) 竞态）
    const intptr_t ls = listenSock_.load();
    if (ls >= 0) {
        closeSocketSafe(ls);
    }

    // 对所有已接入连接（包含尚未 LOGIN 的连接）执行 shutdown，唤醒阻塞的 recv/send。
    // 这里不能直接 close：客户端 socket 的句柄归各工作线程所有，由工作线程退出时
    // 统一关闭，否则 stop() 与工作线程可能重复 close 同一句柄，句柄被复用后会误关新连接。
    {
        std::lock_guard<std::mutex> lock(clientsMutex_);
        for (intptr_t s : clientSocks_) {
            net_detail::shutdownRawSocket(s);
        }
    }

    {
        std::lock_guard<std::mutex> lock(roomMutex_);
        for (int i = 0; i < 2; ++i) {
            if (slots_[i].sock >= 0) {
                slots_[i].sock = -1;
            }
            slots_[i].connected = false;
        }
    }

    if (acceptThread_.joinable()) {
        acceptThread_.join();
    }
    listenSock_.store(-1);

    if (monitorThread_.joinable()) {
        monitorThread_.join();
    }

    std::vector<WorkerEntry> toJoin;
    {
        std::lock_guard<std::mutex> lock(workersMutex_);
        toJoin.swap(workerThreads_);
    }
    for (auto& w : toJoin) {
        if (w.thread.joinable()) {
            w.thread.join();
        }
    }

    // 所有工作线程均已退出，清空连接登记并重置房间，便于同一对象再次 start()
    {
        std::lock_guard<std::mutex> lock(clientsMutex_);
        clientSocks_.clear();
    }
    {
        std::lock_guard<std::mutex> lock(roomMutex_);
        resetRoomLocked();
    }
}

void GameServer::acceptLoop() {
    while (running_.load()) {
        const intptr_t ls = listenSock_.load();
        if (ls < 0) {
            break;
        }

        fd_set readSet;
        FD_ZERO(&readSet);
#ifdef _WIN32
        FD_SET(static_cast<SOCKET>(ls), &readSet);
#else
        FD_SET(static_cast<int>(ls), &readSet);
#endif
        timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = 200000;  // 200ms 轮询一次以便优雅响应 stop()

#ifdef _WIN32
        const int ready = ::select(0, &readSet, nullptr, nullptr, &tv);
#else
        const int ready = ::select(static_cast<int>(ls) + 1, &readSet, nullptr, nullptr, &tv);
#endif
        if (ready <= 0) {
            continue;
        }

        sockaddr_in clientAddr{};
#ifdef _WIN32
        int clientLen = sizeof(clientAddr);
        SOCKET clientSock = ::accept(static_cast<SOCKET>(ls),
                                     reinterpret_cast<sockaddr*>(&clientAddr), &clientLen);
        if (clientSock == INVALID_SOCKET) {
            continue;
        }
#else
        socklen_t clientLen = sizeof(clientAddr);
        int clientSock = ::accept(static_cast<int>(ls),
                                  reinterpret_cast<sockaddr*>(&clientAddr), &clientLen);
        if (clientSock < 0) {
            continue;
        }
#endif

        reapFinishedWorkers();

        const intptr_t cs = static_cast<intptr_t>(clientSock);
        {
            std::lock_guard<std::mutex> lock(clientsMutex_);
            clientSocks_.insert(cs);
        }
        auto doneFlag = std::make_shared<std::atomic<bool>>(false);
        std::lock_guard<std::mutex> lock(workersMutex_);
        workerThreads_.push_back(WorkerEntry{
            std::thread(&GameServer::handleClient, this, cs, doneFlag),
            doneFlag
        });
    }
}

void GameServer::monitorLoop() {
    while (running_.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        if (!running_.load()) break;

        std::vector<std::pair<intptr_t, Message>> toSend;
        std::vector<intptr_t> toShutdown;
        const auto now = std::chrono::steady_clock::now();

        {
            std::lock_guard<std::mutex> lock(roomMutex_);
            for (int i = 0; i < 2; ++i) {
                PlayerSlot& slot = slots_[i];
                if (!slot.occupied) continue;

                // 1. 心跳超时检测（在线连接超过 heartbeatTimeoutSec_ 无任何消息或 PING）
                if (slot.connected) {
                    const auto idleSec = std::chrono::duration_cast<std::chrono::seconds>(
                                             now - slot.lastActive)
                                             .count();
                    if (idleSec >= heartbeatTimeoutSec_) {
                        const intptr_t oldSock = slot.sock;
                        slot.sock = -1;
                        slot.connected = false;
                        slot.disconnectTime = now;
                        if (oldSock >= 0) {
                            toShutdown.push_back(oldSock);
                        }
                        const int otherIdx = 1 - i;
                        if (slots_[otherIdx].connected && slots_[otherIdx].sock >= 0) {
                            toSend.emplace_back(
                                slots_[otherIdx].sock,
                                Message{"QUIT", {std::to_string(slot.id), "HEARTBEAT_TIMEOUT"}});
                        }
                        // 非竞速阶段（Waiting/Finished）心跳超时直接释放槽位，避免永久泄漏
                        if (roomState_ != RoomState::Racing) {
                            slot.occupied = false;
                            if (!slots_[0].occupied && !slots_[1].occupied) {
                                resetRoomLocked();
                            }
                        }
                    }
                } else if (roomState_ == RoomState::Racing) {
                    // 2. 比赛中断线宽限期超时 -> 判定在线方获胜
                    const auto downSec = std::chrono::duration_cast<std::chrono::seconds>(
                                             now - slot.disconnectTime)
                                             .count();
                    if (downSec >= reconnectGraceSec_) {
                        const int otherIdx = 1 - i;
                        if (slots_[otherIdx].occupied && slots_[otherIdx].connected &&
                            winnerId_ == 0) {
                            winnerId_ = slots_[otherIdx].id;
                            roomState_ = RoomState::Finished;
                            Message resMsg{"RESULT",
                                           {std::to_string(winnerId_),
                                            slots_[0].finishTime >= 0 ? formatDouble2(slots_[0].finishTime) : "-1",
                                            slots_[1].finishTime >= 0 ? formatDouble2(slots_[1].finishTime) : "-1"}};
                            toSend.emplace_back(slots_[otherIdx].sock, std::move(resMsg));
                        }
                        slot.occupied = false;
                    }
                }
            }

            // 两名玩家均已离开时（包括 Racing 阶段双方同时异常断线），统一回到 Waiting。
            // 若停留在 Racing，之后新登录的玩家永远等不到 START，房间会卡死到重启服务端。
            if (!slots_[0].occupied && !slots_[1].occupied) {
                resetRoomLocked();
            }
        }

        for (intptr_t s : toShutdown) {
            net_detail::shutdownRawSocket(s);
        }
        for (const auto& item : toSend) {
            sendMessageToSock(item.first, item.second);
        }

        // 定期回收已退出的客户端工作线程，防止长时运行资源累积
        reapFinishedWorkers();
    }
}

void GameServer::handleClient(intptr_t clientSock, std::shared_ptr<std::atomic<bool>> doneFlag) {
    struct DoneGuard {
        std::shared_ptr<std::atomic<bool>> flag;
        ~DoneGuard() {
            if (flag) flag->store(true);
        }
    } guard{std::move(doneFlag)};
    int boundPlayerId = 0;
    std::string recvBuffer;
    char chunk[2048];
    bool voluntaryQuit = false;

    while (running_.load()) {
#ifdef _WIN32
        const int n = ::recv(static_cast<SOCKET>(clientSock), chunk, sizeof(chunk), 0);
#else
        const ssize_t n = ::recv(static_cast<int>(clientSock), chunk, sizeof(chunk), 0);
#endif
        if (n <= 0) {
            break;
        }

        recvBuffer.append(chunk, static_cast<size_t>(n));

        // 按 '\n' 严格分帧，防止 TCP 粘包/拆包
        size_t nlPos = std::string::npos;
        while ((nlPos = recvBuffer.find('\n')) != std::string::npos) {
            std::string line = recvBuffer.substr(0, nlPos);
            recvBuffer.erase(0, nlPos + 1);

            Message msg;
            if (!Message::decode(line, msg)) {
                std::cerr << "[GameServer] 丢弃非法报文: " << line.substr(0, 80) << "\n";
                continue;
            }
            if (msg.type == "QUIT") {
                voluntaryQuit = true;
            }
            processMessage(clientSock, boundPlayerId, msg);
            if (voluntaryQuit) {
                break;
            }
        }

        // 防御恶意客户端发送无换行的超大字节流导致内存耗尽
        if (recvBuffer.size() > Message::MAX_LINE_LENGTH) {
            std::cerr << "[GameServer] 单行报文超长，强制断开异常连接\n";
            break;
        }
        if (voluntaryQuit) {
            break;
        }
    }

    handleDisconnect(clientSock, boundPlayerId, voluntaryQuit);

    // 先从连接登记表移除再 close：stop() 在登记表锁内 shutdown，二者不会对同一句柄
    // 产生重复 close，也不会把已复用的句柄误当成旧连接。
    {
        std::lock_guard<std::mutex> lock(clientsMutex_);
        clientSocks_.erase(clientSock);
    }
    closeSocketSafe(clientSock);
}

void GameServer::processMessage(intptr_t clientSock, int& boundPlayerId, const Message& msg) {
    std::vector<std::pair<intptr_t, Message>> toSend;
    const auto now = std::chrono::steady_clock::now();

    {
        std::lock_guard<std::mutex> lock(roomMutex_);

        // 刷新已绑定玩家的活跃时间戳
        if (boundPlayerId == 1 || boundPlayerId == 2) {
            PlayerSlot& me = slots_[boundPlayerId - 1];
            if (me.sock == clientSock) {
                me.lastActive = now;
            }
        }

        if (msg.type == "LOGIN") {
            if (msg.fields.empty() || msg.fields[0].empty()) {
                toSend.emplace_back(clientSock, Message{"ERROR", {"昵称不能为空"}});
            } else if (boundPlayerId != 0) {
                toSend.emplace_back(clientSock, Message{"ERROR", {"当前连接已登录"}});
            } else if (roomState_ == RoomState::Racing &&
                       (slots_[0].occupied || slots_[1].occupied)) {
                // 比赛进行中不允许新玩家顶替空位，避免加入一个永远不会收到 START 的半局
                toSend.emplace_back(clientSock, Message{"ERROR", {"竞速进行中，无法加入房间"}});
            } else {
                const std::string& playerName = msg.fields[0];

                // 先做只读校验：昵称是否已在线占用、Finished 房间是否仍满员。
                // 全部校验通过后才修改房间，避免失败的 LOGIN 把现有玩家状态重置。
                bool dupOnline = false;
                for (int i = 0; i < 2; ++i) {
                    if (slots_[i].occupied && slots_[i].connected && slots_[i].name == playerName) {
                        dupOnline = true;
                    }
                }
                const bool finishedRoomFull =
                    roomState_ == RoomState::Finished &&
                    slots_[0].connected && slots_[1].connected;

                if (dupOnline) {
                    toSend.emplace_back(clientSock, Message{"ERROR", {"昵称已在线，请更换昵称"}});
                } else if (finishedRoomFull) {
                    toSend.emplace_back(clientSock, Message{"ERROR", {"房间已满（最多 2 人）"}});
                } else {
                    // 若上一局已结束，允许无缝开启下一局：
                    // - 无人在线时完全重置房间
                    // - 仍有一人在线时，将房间切回 Waiting 并重置在线玩家本局状态，等待双方重新 MAP_REQ
                    if (roomState_ == RoomState::Finished) {
                        if (!slots_[0].connected && !slots_[1].connected) {
                            resetRoomLocked();
                        } else {
                            roomState_ = RoomState::Waiting;
                            winnerId_ = 0;
                            for (int i = 0; i < 2; ++i) {
                                if (slots_[i].connected) {
                                    slots_[i].mapReady = false;
                                    slots_[i].steps = 0;
                                    slots_[i].finishTime = -1.0;
                                    slots_[i].row = map_.start().row;
                                    slots_[i].col = map_.start().col;
                                } else {
                                    slots_[i].occupied = false;
                                    slots_[i].sock = -1;
                                    slots_[i].connected = false;
                                }
                            }
                        }
                    } else if (roomState_ == RoomState::Racing) {
                        // 两名玩家都已离开时才会走到这里（正常由 monitorLoop 复位），
                        // 再做一次兜底复位，确保后续 MAP_REQ 能正常触发 START。
                        resetRoomLocked();
                    }

                    int freeIdx = -1;
                    for (int i = 0; i < 2; ++i) {
                        if (!slots_[i].occupied) {
                            freeIdx = i;
                            break;
                        }
                    }
                    if (freeIdx == -1) {
                        toSend.emplace_back(clientSock, Message{"ERROR", {"房间已满（最多 2 人）"}});
                    } else {
                        PlayerSlot& slot = slots_[freeIdx];
                        slot.id = freeIdx + 1;
                        slot.name = playerName;
                        slot.sock = clientSock;
                        slot.occupied = true;
                        slot.connected = true;
                        slot.mapReady = false;
                        slot.row = map_.start().row;
                        slot.col = map_.start().col;
                        slot.steps = 0;
                        slot.finishTime = -1.0;
                        slot.lastActive = now;
                        boundPlayerId = slot.id;

                        int count = (slots_[0].occupied ? 1 : 0) + (slots_[1].occupied ? 1 : 0);
                        toSend.emplace_back(clientSock,
                                            Message{"LOGIN_OK",
                                                    {std::to_string(slot.id),
                                                     slot.name,
                                                     std::to_string(count)}});
                    }
                }
            }
        } else if (msg.type == "RECONNECT") {
            if (boundPlayerId != 0) {
                toSend.emplace_back(clientSock, Message{"ERROR", {"当前连接已绑定玩家，禁止重复重连"}});
            } else if (msg.fields.empty() || msg.fields[0].empty()) {
                toSend.emplace_back(clientSock, Message{"ERROR", {"重连缺少昵称"}});
            } else {
                const std::string& playerName = msg.fields[0];
                int matchIdx = -1;
                for (int i = 0; i < 2; ++i) {
                    if (slots_[i].occupied && !slots_[i].connected && slots_[i].name == playerName) {
                        matchIdx = i;
                        break;
                    }
                }
                if (matchIdx == -1) {
                    toSend.emplace_back(clientSock, Message{"ERROR", {"未找到可恢复的断线会话"}});
                } else {
                    PlayerSlot& me = slots_[matchIdx];
                    PlayerSlot& other = slots_[1 - matchIdx];
                    me.sock = clientSock;
                    me.connected = true;
                    me.lastActive = now;
                    boundPlayerId = me.id;

                    int count = (slots_[0].occupied ? 1 : 0) + (slots_[1].occupied ? 1 : 0);
                    toSend.emplace_back(clientSock,
                                        Message{"LOGIN_OK",
                                                {std::to_string(me.id), me.name, std::to_string(count)}});
                    toSend.emplace_back(clientSock,
                                        Message{"MAP_DATA",
                                                {std::to_string(map_.rows()),
                                                 std::to_string(map_.cols()),
                                                 mapFlat_}});
                    toSend.emplace_back(clientSock,
                                        Message{"SYNC_STATE",
                                                {std::to_string(me.id),
                                                 std::to_string(me.row),
                                                 std::to_string(me.col),
                                                 std::to_string(me.steps),
                                                 std::to_string(other.row),
                                                 std::to_string(other.col),
                                                 std::to_string(other.steps)}});
                    if (other.connected && other.sock >= 0) {
                        toSend.emplace_back(other.sock,
                                            Message{"RECONNECT_OK", {std::to_string(me.id), me.name}});
                    }
                }
            }
        } else if (msg.type == "MAP_REQ") {
            if (boundPlayerId != 1 && boundPlayerId != 2) {
                toSend.emplace_back(clientSock, Message{"ERROR", {"请先 LOGIN 再请求地图"}});
            } else {
                PlayerSlot& me = slots_[boundPlayerId - 1];
                me.mapReady = true;
                toSend.emplace_back(clientSock,
                                    Message{"MAP_DATA",
                                            {std::to_string(map_.rows()),
                                             std::to_string(map_.cols()),
                                             mapFlat_}});

                // 两名玩家均在线且加载地图后，广播 START 正式开跑
                if (roomState_ == RoomState::Waiting &&
                    slots_[0].connected && slots_[1].connected &&
                    slots_[0].mapReady && slots_[1].mapReady) {
                    roomState_ = RoomState::Racing;
                    winnerId_ = 0;
                    const std::string ts = std::to_string(currentEpochMs());
                    toSend.emplace_back(slots_[0].sock, Message{"START", {ts}});
                    toSend.emplace_back(slots_[1].sock, Message{"START", {ts}});
                }
            }
        } else if (msg.type == "POS") {
            int pid = 0, r = 0, c = 0, st = 0;
            if (boundPlayerId != 1 && boundPlayerId != 2) {
                // 未登录忽略
            } else if (roomState_ != RoomState::Racing) {
                // 非竞速阶段忽略坐标上报
            } else if (msg.fields.size() < 4 ||
                       !Message::tryParseInt(msg.fields[0], pid) ||
                       !Message::tryParseInt(msg.fields[1], r) ||
                       !Message::tryParseInt(msg.fields[2], c) ||
                       !Message::tryParseInt(msg.fields[3], st)) {
                std::cerr << "[GameServer] 丢弃字段非法的 POS 报文\n";
            } else if (pid != boundPlayerId || !map_.isWalkable(r, c) || st < 0) {
                std::cerr << "[GameServer] 拒绝非法编号或越界坐标的 POS 报文\n";
            } else {
                PlayerSlot& me = slots_[boundPlayerId - 1];
                me.row = r;
                me.col = c;
                me.steps = st;

                PlayerSlot& other = slots_[2 - boundPlayerId];
                if (other.connected && other.sock >= 0) {
                    toSend.emplace_back(other.sock, msg);
                }
            }
        } else if (msg.type == "FINISH") {
            int pid = 0;
            double elapsed = 0.0;
            if (boundPlayerId != 1 && boundPlayerId != 2) {
                toSend.emplace_back(clientSock, Message{"ERROR", {"未登录无法上报完赛"}});
            } else if (roomState_ != RoomState::Racing) {
                // 非竞速阶段不记录 finishTime，防止重开前脏数据污染
            } else if (msg.fields.size() < 2 ||
                       !Message::tryParseInt(msg.fields[0], pid) ||
                       !Message::tryParseDouble(msg.fields[1], elapsed) ||
                       pid != boundPlayerId || elapsed < 0.0) {
                std::cerr << "[GameServer] 丢弃非法 FINISH 报文\n";
            } else {
                PlayerSlot& me = slots_[boundPlayerId - 1];
                if (me.finishTime < 0.0) {
                    me.finishTime = elapsed;
                }
                // 权威判胜：互斥锁内仅第一条到达的 FINISH 锁定 winnerId_
                if (winnerId_ == 0) {
                    winnerId_ = boundPlayerId;
                    roomState_ = RoomState::Finished;
                    Message resultMsg{
                        "RESULT",
                        {std::to_string(winnerId_),
                         slots_[0].finishTime >= 0.0 ? formatDouble2(slots_[0].finishTime) : "-1",
                         slots_[1].finishTime >= 0.0 ? formatDouble2(slots_[1].finishTime) : "-1"}};
                    for (int i = 0; i < 2; ++i) {
                        if (slots_[i].connected && slots_[i].sock >= 0) {
                            toSend.emplace_back(slots_[i].sock, resultMsg);
                        }
                    }
                }
            }
        } else if (msg.type == "PING") {
            toSend.emplace_back(clientSock, Message{"PONG", {}});
        } else if (msg.type == "QUIT") {
            // 实际清理在 handleDisconnect 中统一执行
        } else {
            std::cerr << "[GameServer] 丢弃未知消息类型: " << msg.type << "\n";
        }
    }

    // 出锁后再执行全部网络发送，防止慢连接阻塞房间互斥锁
    for (const auto& item : toSend) {
        sendMessageToSock(item.first, item.second);
    }
}

void GameServer::handleDisconnect(intptr_t clientSock, int boundPlayerId, bool voluntaryQuit) {
    if (boundPlayerId != 1 && boundPlayerId != 2) {
        return;
    }

    std::vector<std::pair<intptr_t, Message>> toSend;
    {
        std::lock_guard<std::mutex> lock(roomMutex_);
        PlayerSlot& me = slots_[boundPlayerId - 1];

        // 关键保护：若玩家已通过 RECONNECT 绑定到新的 socket，旧线程不得覆盖或清理新会话
        if (me.sock != clientSock) {
            return;
        }

        me.sock = -1;
        me.connected = false;
        me.disconnectTime = std::chrono::steady_clock::now();

        PlayerSlot& other = slots_[2 - boundPlayerId];
        if (voluntaryQuit || roomState_ != RoomState::Racing) {
            // 主动退出或非比赛阶段：直接释放槽位
            me.occupied = false;
            if (other.connected && other.sock >= 0) {
                toSend.emplace_back(other.sock,
                                    Message{"QUIT", {std::to_string(boundPlayerId), "LEFT"}});
            }
            if (!slots_[0].occupied && !slots_[1].occupied) {
                resetRoomLocked();
            }
        } else {
            // 竞速中意外断线：保留槽位进入 30 秒重连宽限期，并通知对手
            if (other.connected && other.sock >= 0) {
                toSend.emplace_back(
                    other.sock,
                    Message{"QUIT", {std::to_string(boundPlayerId), "DISCONNECTED_WAIT"}});
            }
        }
    }

    for (const auto& item : toSend) {
        sendMessageToSock(item.first, item.second);
    }
}

}  // namespace maze
