#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "algo/MazeMap.h"
#include "net_store/Message.h"

namespace maze {

/**
 * @brief TCP 联机竞速服务端（多线程 + 互斥锁 + 权威判胜 + 心跳与断线重连）
 *
 * 负责监听客户端 TCP 连接、管理双人竞速房间、统一下发迷宫地图、
 * 实时转发双方坐标、在互斥锁保护下唯一判定首个 FINISH 为胜者，
 * 并通过后台巡检线程支持心跳超时检测与 30 秒断线重连恢复。
 */
class GameServer {
public:
    static constexpr uint16_t DEFAULT_PORT = 9090;

    GameServer();
    ~GameServer();

    GameServer(const GameServer&) = delete;
    GameServer& operator=(const GameServer&) = delete;

    /**
     * @brief 配置心跳超时与断线重连宽限时间（默认 10 秒 / 30 秒，测试可调短）
     */
    void setTimeouts(int heartbeatTimeoutSec, int reconnectGraceSec);

    /**
     * @brief 设置服务端将下发的对战地图对象
     */
    void setMazeMap(const MazeMap& map);

    /**
     * @brief 从文本文件加载对战地图并启动 TCP 监听
     * @param port        监听端口（传 0 表示由系统自动分配空闲端口）
     * @param mapFilePath 地图文件路径（若已通过 setMazeMap 设置则可传空）
     * @param errMsg      启动失败时的错误描述
     */
    bool start(uint16_t port, const std::string& mapFilePath, std::string& errMsg);

    /**
     * @brief 优雅停止服务端，关闭监听与所有客户端连接并回收工作线程
     */
    void stop();

    bool isRunning() const { return running_.load(); }
    uint16_t boundPort() const { return boundPort_.load(); }

private:
    enum class RoomState {
        Waiting,   ///< 等待两名玩家加入并请求地图
        Racing,    ///< 竞速进行中
        Finished   ///< 本局已产生胜者
    };

    struct PlayerSlot {
        int id = 0;                   ///< 1 或 2
        std::string name;             ///< 玩家昵称
        intptr_t sock = -1;           ///< 底层 socket 句柄（-1 表示未连接）
        bool occupied = false;        ///< 槽位是否已被占用
        bool connected = false;       ///< 当前 TCP 是否在线
        bool mapReady = false;        ///< 是否已请求并收到地图
        int row = 0;                  ///< 最新行坐标
        int col = 0;                  ///< 最新列坐标
        int steps = 0;                ///< 最新步数
        double finishTime = -1.0;     ///< 完赛用时（<0 表示未完赛）
        std::chrono::steady_clock::time_point lastActive;
        std::chrono::steady_clock::time_point disconnectTime;
    };

    struct WorkerEntry {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> done;
    };

    void acceptLoop();
    void monitorLoop();
    void reapFinishedWorkers();
    void handleClient(intptr_t clientSock, std::shared_ptr<std::atomic<bool>> doneFlag);
    void processMessage(intptr_t clientSock, int& boundPlayerId, const Message& msg);
    void handleDisconnect(intptr_t clientSock, int boundPlayerId, bool voluntaryQuit);
    void resetRoomLocked();

    static bool sendMessageToSock(intptr_t sock, const Message& msg);
    static void closeSocketSafe(intptr_t sock);

    std::atomic<bool> running_{false};
    std::atomic<uint16_t> boundPort_{0};
    std::atomic<intptr_t> listenSock_{-1};

    int heartbeatTimeoutSec_ = 10;
    int reconnectGraceSec_ = 30;

    MazeMap map_;
    std::string mapFlat_;

    mutable std::mutex roomMutex_;
    RoomState roomState_ = RoomState::Waiting;
    int winnerId_ = 0;
    PlayerSlot slots_[2];

    std::thread acceptThread_;
    std::thread monitorThread_;
    std::mutex workersMutex_;
    std::vector<WorkerEntry> workerThreads_;

    /// 全部已接入连接的 socket 登记表（包含尚未 LOGIN 的连接），供 stop() 统一 shutdown
    std::mutex clientsMutex_;
    std::unordered_set<intptr_t> clientSocks_;
};

}  // namespace maze
