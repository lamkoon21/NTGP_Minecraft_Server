#ifndef SESSION_H
#define SESSION_H

#include "protocol.h"
#include <ws2tcpip.h>
#include <atomic>
#include <cstdint>
#include <vector>

constexpr int MAX_PLAYERS = 3;
static_assert(MAX_PLAYERS >= 1 && MAX_PLAYERS <= INVALID_PLAYER_ID, "MAX_PLAYERS must be between 1 and 255");

enum class SessionState : uint8_t {
    FREE,
    JOINING,
    PLAYING,
    CLOSING,
};

struct Session {
    // g_sessionCS 보호 대상
    SessionState state = SessionState::FREE;
    SOCKET   sock = INVALID_SOCKET;
    char     ip[INET_ADDRSTRLEN] = {};
    uint32_t gen = 0; // 이전 세션의 지연 입력 식별용 세대 번호
    HANDLE   hRecvThread = nullptr;
    HANDLE   hSendThread = nullptr;

    // sendCS 보호 대상
    CRITICAL_SECTION  sendCS;
    std::vector<char> sendBuf;

    HANDLE hSendEvent = nullptr; // 자동 리셋 송신 알림 이벤트
    std::atomic<bool> closing{ false };
};

extern Session          g_sessions[MAX_PLAYERS];
extern CRITICAL_SECTION g_sessionCS;

// g_sessionCS 잠금 상태에서 빈 슬롯 번호 반환 (없으면 -1)
int  FindEmptySlot();

// 빈 슬롯 등록 및 송수신 스레드 생성 (-1: 정원 초과, -2: 스레드 생성 실패)
int  OpenSession(SOCKET sock, const char* ip);

// 대상 세션의 송신 버퍼에 패킷 등록 및 송신 스레드 알림
void QueuePacket(int id, const void* packet);

// PLAYING 상태 세션에 패킷 등록 (except는 제외, -1이면 전원)
void QueueToAll(const void* packet, int except);

// 소켓을 닫지 않고 종료 플래그 설정 및 송신 스레드 깨우기
void RequestDisconnect(int id);

// 종료된 CLOSING 세션의 소켓, 핸들 정리 및 슬롯 반환
void CleanupClients();

#endif
