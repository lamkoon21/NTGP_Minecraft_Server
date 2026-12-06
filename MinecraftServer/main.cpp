#include "server.h"
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <random>
#include <string>

HANDLE           g_hQuitEvent = nullptr;
CRITICAL_SECTION g_logCS;

int main()
{
    WSADATA wsa;
    const int startup = WSAStartup(MAKEWORD(2, 2), &wsa);
    if (startup != 0) {
        std::cerr << "WSAStartup() 실패, 오류 코드 " << startup << '\n';
        return 1;
    }

    SOCKET listen_sock = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_sock == INVALID_SOCKET) {
        std::cerr << "socket() 실패, 오류 코드 " << WSAGetLastError() << '\n';
        WSACleanup();
        return 1;
    }

    BOOL reuse = TRUE;
    if (setsockopt(listen_sock, SOL_SOCKET, SO_REUSEADDR,
                   reinterpret_cast<const char*>(&reuse), sizeof(reuse)) == SOCKET_ERROR) {
        std::cerr << "setsockopt(SO_REUSEADDR) 실패, 오류 코드 " << WSAGetLastError() << " (계속 진행)\n";
    }

    sockaddr_in serveraddr = {};
    serveraddr.sin_family = AF_INET;
    serveraddr.sin_addr.s_addr = htonl(INADDR_ANY);
    serveraddr.sin_port = htons(SERVER_PORT);
    if (bind(listen_sock, reinterpret_cast<sockaddr*>(&serveraddr), sizeof(serveraddr)) == SOCKET_ERROR) {
        std::cerr << "bind() 실패, 오류 코드 " << WSAGetLastError()
                  << " (포트 " << SERVER_PORT << "를 다른 프로그램이 쓰고 있는지 확인)\n";
        closesocket(listen_sock);
        WSACleanup();
        return 1;
    }

    if (listen(listen_sock, SOMAXCONN) == SOCKET_ERROR) {
        std::cerr << "listen() 실패, 오류 코드 " << WSAGetLastError() << '\n';
        closesocket(listen_sock);
        WSACleanup();
        return 1;
    }

    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_int_distribution<int> dis(0, 1000);
    const int32_t seed = dis(gen);

    InitializeCriticalSection(&g_logCS);
    InitializeCriticalSection(&g_sessionCS);
    InitializeCriticalSection(&g_inQueueCS);

    g_hQuitEvent = CreateEvent(nullptr, TRUE, FALSE, nullptr);
    bool ok = (g_hQuitEvent != nullptr);
    for (Session& s : g_sessions) {
        InitializeCriticalSection(&s.sendCS);
        s.hSendEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
        if (s.hSendEvent == nullptr)
            ok = false;
    }
    if (!ok)
        Log("CreateEvent() 실패");

    HANDLE hAccept = nullptr;
    HANDLE hLogic = nullptr;
    if (ok) {
        hAccept = CreateThread(nullptr, 0, AcceptThread, reinterpret_cast<LPVOID>(listen_sock), 0, nullptr);
        if (hAccept != nullptr)
            hLogic = CreateThread(nullptr, 0, LogicThread,
                                  reinterpret_cast<LPVOID>(static_cast<intptr_t>(seed)), 0, nullptr);

        if (hAccept == nullptr || hLogic == nullptr) {
            Log("CreateThread() 실패, 오류 코드 %lu", GetLastError());
            ok = false;
        }
    }

    if (ok) {
        Log("서버 시작 : 포트 %d, 월드 시드 %d, 정원 %d명 (명령 : quit, status)", SERVER_PORT, seed, MAX_PLAYERS);

        std::string command;
        while (std::getline(std::cin, command) && command != "quit") {
            if (command == "status")
                PrintStatus();
            else if (!command.empty())
                Log("알 수 없는 명령 : %s (quit, status)", command.c_str());
        }
    }

    Log("서버 종료 중...");
    if (g_hQuitEvent != nullptr)
        SetEvent(g_hQuitEvent);

    // 세션 표를 변경하는 Accept, Logic 스레드 먼저 대기
    HANDLE threads[2];
    DWORD count = 0;
    if (hAccept != nullptr) threads[count++] = hAccept;
    if (hLogic != nullptr)  threads[count++] = hLogic;
    if (count > 0)
        WaitForMultipleObjects(count, threads, TRUE, INFINITE);

    for (const Session& s : g_sessions) {
        if (s.hRecvThread != nullptr) WaitForSingleObject(s.hRecvThread, INFINITE);
        if (s.hSendThread != nullptr) WaitForSingleObject(s.hSendThread, INFINITE);
    }

    for (Session& s : g_sessions) {
        if (s.sock != INVALID_SOCKET)  closesocket(s.sock);
        if (s.hRecvThread != nullptr)  CloseHandle(s.hRecvThread);
        if (s.hSendThread != nullptr)  CloseHandle(s.hSendThread);
        if (s.hSendEvent != nullptr)   CloseHandle(s.hSendEvent);
        DeleteCriticalSection(&s.sendCS);
    }
    closesocket(listen_sock);
    if (hAccept != nullptr)      CloseHandle(hAccept);
    if (hLogic != nullptr)       CloseHandle(hLogic);
    if (g_hQuitEvent != nullptr) CloseHandle(g_hQuitEvent);

    Log("서버 종료");
    DeleteCriticalSection(&g_inQueueCS);
    DeleteCriticalSection(&g_sessionCS);
    DeleteCriticalSection(&g_logCS);
    WSACleanup();
    return ok ? 0 : 1;
}

// 시각 접두어를 붙여 스레드 안전하게 콘솔 로그 한 줄 출력
void Log(const char* fmt, ...)
{
    constexpr int LOG_LINE_SIZE = 512;

    SYSTEMTIME now;
    GetLocalTime(&now);

    char line[LOG_LINE_SIZE];
    const int prefix = std::snprintf(line, sizeof(line), "[%02d:%02d:%02d.%03d] ",
                                     now.wHour, now.wMinute, now.wSecond, now.wMilliseconds);
    va_list args;
    va_start(args, fmt);
    const int body = std::vsnprintf(line + prefix, sizeof(line) - prefix, fmt, args);
    va_end(args);

    if (body >= LOG_LINE_SIZE - prefix)
        std::memcpy(line + LOG_LINE_SIZE - 4, "...", 4);

    EnterCriticalSection(&g_logCS);
    std::puts(line);
    std::fflush(stdout);
    LeaveCriticalSection(&g_logCS);
}

void PrintStatus()
{
    static const char* const STATE_NAMES[] = { "FREE", "JOINING", "PLAYING", "CLOSING" };

    // 잠금 중첩 방지를 위해 각 공유 데이터를 따로 복사 후 출력
    SessionState states[MAX_PLAYERS];
    uint32_t gens[MAX_PLAYERS];
    EnterCriticalSection(&g_sessionCS);
    for (int i = 0; i < MAX_PLAYERS; ++i) {
        states[i] = g_sessions[i].state;
        gens[i] = g_sessions[i].gen;
    }
    LeaveCriticalSection(&g_sessionCS);

    size_t pending[MAX_PLAYERS];
    for (int i = 0; i < MAX_PLAYERS; ++i) {
        EnterCriticalSection(&g_sessions[i].sendCS);
        pending[i] = g_sessions[i].sendBuf.size();
        LeaveCriticalSection(&g_sessions[i].sendCS);
    }

    EnterCriticalSection(&g_inQueueCS);
    const size_t queued = g_inQueue.size();
    LeaveCriticalSection(&g_inQueueCS);

    Log("틱 %u, 틱 처리 평균 %.2fms / 최대 %.2fms, 입력 큐 %zu건",
        g_tickStats.tick.load(), g_tickStats.avgUs.load() / 1000.0, g_tickStats.maxUs.load() / 1000.0, queued);
    for (int i = 0; i < MAX_PLAYERS; ++i) {
        const bool closing = (states[i] != SessionState::FREE) && g_sessions[i].closing.load();
        Log("  슬롯 %d : %-7s 세대 %u, 송신 대기 %zu바이트%s",
            i, STATE_NAMES[static_cast<int>(states[i])], gens[i], pending[i], closing ? " (끊는 중)" : "");
    }
}
