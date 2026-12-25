#pragma once

#include <cstdint>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace maze {
namespace net_detail {

/**
 * @brief WinSock2 进程级 RAII 初始化守卫
 *
 * 使用静态局部对象保证整个进程生命周期内仅执行一次 WSAStartup/WSACleanup，
 * 支持单进程内同时启动 GameServer 与多个 NetClient 而不互相干扰。
 */
inline bool ensureSocketRuntime() {
#ifdef _WIN32
    struct WsaGuard {
        bool ok = false;
        WsaGuard() {
            WSADATA wsaData{};
            ok = (WSAStartup(MAKEWORD(2, 2), &wsaData) == 0);
        }
        ~WsaGuard() {
            if (ok) {
                WSACleanup();
            }
        }
    };
    static WsaGuard guard;
    return guard.ok;
#else
    return true;
#endif
}

/**
 * @brief 仅关闭 socket 的读写方向而不释放句柄
 *
 * 用于跨线程唤醒阻塞在 recv/send 上的工作线程：句柄的最终 close 始终由
 * 持有该连接的线程执行，避免多个线程重复 close 同一句柄（句柄被复用后
 * 可能误关新连接）。
 */
inline void shutdownRawSocket(intptr_t sock) {
    if (sock < 0) return;
#ifdef _WIN32
    ::shutdown(static_cast<SOCKET>(sock), SD_BOTH);
#else
    ::shutdown(static_cast<int>(sock), SHUT_RDWR);
#endif
}

inline void closeRawSocket(intptr_t sock) {
    if (sock < 0) return;
    shutdownRawSocket(sock);
#ifdef _WIN32
    ::closesocket(static_cast<SOCKET>(sock));
#else
    ::close(static_cast<int>(sock));
#endif
}

/**
 * @brief 循环发送完整字节流，防止 TCP short-write 导致报文截断
 */
inline bool sendAllRaw(intptr_t sock, const std::string& data) {
    if (sock < 0) return false;
    size_t sentTotal = 0;
    while (sentTotal < data.size()) {
        const size_t remaining = data.size() - sentTotal;
        const int chunkLen = static_cast<int>(remaining > 16384 ? 16384 : remaining);
#ifdef _WIN32
        const int n = ::send(static_cast<SOCKET>(sock), data.data() + sentTotal, chunkLen, 0);
#else
        const ssize_t n = ::send(static_cast<int>(sock), data.data() + sentTotal,
                                 static_cast<size_t>(chunkLen), 0);
#endif
        if (n <= 0) {
            return false;
        }
        sentTotal += static_cast<size_t>(n);
    }
    return true;
}

}  // namespace net_detail
}  // namespace maze
