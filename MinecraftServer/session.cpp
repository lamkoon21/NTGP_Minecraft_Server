#include "session.h"
#include "server.h"

Session          g_sessions[MAX_PLAYERS];
CRITICAL_SECTION g_sessionCS;

int FindEmptySlot()
{
    for (int i = 0; i < MAX_PLAYERS; ++i) {
        if (g_sessions[i].state == SessionState::FREE)
            return i;
    }
    return -1;
}

int OpenSession(SOCKET sock, const char* ip)
{
    EnterCriticalSection(&g_sessionCS);
    const int id = FindEmptySlot();
    if (id == -1) {
        LeaveCriticalSection(&g_sessionCS);
        return -1;
    }
    Session& s = g_sessions[id];
    s.state = SessionState::JOINING;
    s.sock = sock;
    strncpy_s(s.ip, sizeof(s.ip), ip, _TRUNCATE);
    ++s.gen;
    s.closing = false;
    LeaveCriticalSection(&g_sessionCS);

    EnterCriticalSection(&s.sendCS);
    s.sendBuf.clear();
    LeaveCriticalSection(&s.sendCS);

    // 스레드 핸들을 세션 표에 기록한 뒤 실행하도록 일시 중지 상태로 생성
    LPVOID arg = reinterpret_cast<LPVOID>(static_cast<intptr_t>(id));
    HANDLE hRecv = CreateThread(nullptr, 0, RecvThread, arg, CREATE_SUSPENDED, nullptr);
    HANDLE hSend = (hRecv != nullptr) ? CreateThread(nullptr, 0, SendThread, arg, CREATE_SUSPENDED, nullptr) : nullptr;

    if (hRecv == nullptr || hSend == nullptr) {
        Log("CreateThread() 실패, 오류 코드 %lu : 슬롯 %d 연결을 닫음", GetLastError(), id);

        if (hRecv != nullptr) {
            RequestDisconnect(id);
            ResumeThread(hRecv);
            WaitForSingleObject(hRecv, INFINITE);
            CloseHandle(hRecv);
        }
        closesocket(sock);

        // 세대 번호를 올려 중단된 RecvThread의 퇴장 입력 무시 유도
        EnterCriticalSection(&g_sessionCS);
        s.state = SessionState::FREE;
        s.sock = INVALID_SOCKET;
        ++s.gen;
        LeaveCriticalSection(&g_sessionCS);
        return -2;
    }

    EnterCriticalSection(&g_sessionCS);
    s.hRecvThread = hRecv;
    s.hSendThread = hSend;
    LeaveCriticalSection(&g_sessionCS);

    ResumeThread(hRecv);
    ResumeThread(hSend);
    return id;
}

void QueuePacket(int id, const void* packet)
{
    PacketHeader header;
    memcpy(&header, packet, sizeof(header));
    const int size = header.size;

    if (size < static_cast<int>(sizeof(PacketHeader)) || size > MAX_PACKET_SIZE) {
        Log("QueuePacket() : 크기가 잘못된 패킷을 버림 (종류 %d, %d바이트)", header.type, size);
        return;
    }

    Session& s = g_sessions[id];
    if (s.closing.load())
        return;

    const char* bytes = static_cast<const char*>(packet);
    EnterCriticalSection(&s.sendCS);
    s.sendBuf.insert(s.sendBuf.end(), bytes, bytes + size);
    const bool overflow = s.sendBuf.size() > MAX_SEND_BUFFER;
    LeaveCriticalSection(&s.sendCS);

    if (overflow) {
        Log("[끊기] id %d : 송신 대기가 %zu바이트를 넘음", id, MAX_SEND_BUFFER);
        RequestDisconnect(id);
        return;
    }
    SetEvent(s.hSendEvent);
}

void RequestDisconnect(int id)
{
    g_sessions[id].closing = true;
    SetEvent(g_sessions[id].hSendEvent);
}

void QueueToAll(const void* packet, int except)
{
    if (packet == nullptr)
        return;

    int targets[MAX_PLAYERS];
    int count = 0;

    // g_sessionCS와 sendCS 중첩 방지를 위해 대상 목록만 복사 후 잠금 해제
    EnterCriticalSection(&g_sessionCS);
    for (int id = 0; id < MAX_PLAYERS; ++id) {
        if (id != except && g_sessions[id].state == SessionState::PLAYING)
            targets[count++] = id;
    }
    LeaveCriticalSection(&g_sessionCS);

    for (int i = 0; i < count; ++i)
        QueuePacket(targets[i], packet);
}

void CleanupClients()
{
    for (int id = 0; id < MAX_PLAYERS; ++id) {
        Session& s = g_sessions[id];

        // CLOSING 상태이고 송수신 스레드가 모두 종료된 세션만 회수
        EnterCriticalSection(&g_sessionCS);
        const SOCKET sock = s.sock;
        const HANDLE threads[] = { s.hRecvThread, s.hSendThread };
        const bool finished = (s.state == SessionState::CLOSING) &&
                              (WaitForMultipleObjects(2, threads, TRUE, 0) < WAIT_OBJECT_0 + 2);
        if (finished) {
            s.sock = INVALID_SOCKET;
            s.hRecvThread = nullptr;
            s.hSendThread = nullptr;
        }
        LeaveCriticalSection(&g_sessionCS);
        if (!finished)
            continue;

        closesocket(sock);
        CloseHandle(threads[0]);
        CloseHandle(threads[1]);

        EnterCriticalSection(&s.sendCS);
        s.sendBuf.clear();
        LeaveCriticalSection(&s.sendCS);

        EnterCriticalSection(&g_sessionCS);
        s.state = SessionState::FREE;
        LeaveCriticalSection(&g_sessionCS);

        Log("[정리] id %d : 슬롯 비움", id);
    }
}
