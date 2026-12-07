#ifndef SERVER_H
#define SERVER_H

#include "protocol.h"
#include "session.h"
#include <atomic>
#include <cstdint>
#include <vector>

constexpr int    SELECT_TIMEOUT_MS = 200;
constexpr DWORD  SEND_TIMEOUT_MS = 5 * 60 * 1000;
constexpr size_t MAX_SEND_BUFFER = 1024 * 1024;

enum class InputKind : uint8_t { PACKET, LEAVE };

struct InputMsg {
    int       id = 0;
    uint32_t  gen = 0; // 슬롯 재사용 구분용 세대 번호
    InputKind kind = InputKind::PACKET;
    char      packet[MAX_PACKET_SIZE] = {};
};

extern std::vector<InputMsg> g_inQueue;
extern CRITICAL_SECTION      g_inQueueCS;

extern HANDLE           g_hQuitEvent; // 수동 리셋 종료 이벤트
extern CRITICAL_SECTION g_logCS;

struct TickStats {
    std::atomic<uint32_t> tick{ 0 };
    std::atomic<uint32_t> avgUs{ 0 };
    std::atomic<uint32_t> maxUs{ 0 };
};
extern TickStats g_tickStats;

void Log(const char* fmt, ...);
void PrintStatus();

DWORD WINAPI AcceptThread(LPVOID arg);
void RejectConnection(SOCKET sock, uint8_t reason);
DWORD WINAPI RecvThread(LPVOID arg);
void PushInput(int id, uint32_t gen, InputKind kind, const char* packet);
DWORD WINAPI SendThread(LPVOID arg);

DWORD WINAPI LogicThread(LPVOID arg);
void ProcessInput(const InputMsg& msg);
void HandleHello(int id, const char* packet);
void QueueJoinData(int id);
void HandleMove(int id, const char* packet);
void HandleBlockChange(int id, const char* packet);
void HandleLeave(int id);
void BroadcastSnapshot(uint32_t tick);

#endif
