#include "server.h"
#include <ws2tcpip.h>

std::vector<InputMsg> g_inQueue;
CRITICAL_SECTION      g_inQueueCS;

DWORD WINAPI AcceptThread(LPVOID arg)
{
    const SOCKET listen_sock = static_cast<SOCKET>(reinterpret_cast<UINT_PTR>(arg));

    while (true) {
        fd_set readset;
        FD_ZERO(&readset);
        FD_SET(listen_sock, &readset);
        timeval timeout = { 0, SELECT_TIMEOUT_MS * 1000 };

        const int ready = select(0, &readset, nullptr, nullptr, &timeout);
        const int select_error = (ready == SOCKET_ERROR) ? WSAGetLastError() : 0;

        if (WaitForSingleObject(g_hQuitEvent, 0) != WAIT_TIMEOUT)
            break;

        if (ready == SOCKET_ERROR) {
            Log("select() 실패, 오류 코드 %d", select_error);
            WaitForSingleObject(g_hQuitEvent, SELECT_TIMEOUT_MS);
            continue;
        }

        if (ready == 0)
            continue;

        sockaddr_in clientaddr = {};
        int addrlen = sizeof(clientaddr);
        SOCKET client_sock = accept(listen_sock, reinterpret_cast<sockaddr*>(&clientaddr), &addrlen);
        if (client_sock == INVALID_SOCKET) {
            Log("accept() 실패, 오류 코드 %d", WSAGetLastError());
            continue;
        }

        char ip[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &clientaddr.sin_addr, ip, sizeof(ip));
        const int port = ntohs(clientaddr.sin_port);

        BOOL nodelay = TRUE;
        if (setsockopt(client_sock, IPPROTO_TCP, TCP_NODELAY,
                       reinterpret_cast<const char*>(&nodelay), sizeof(nodelay)) == SOCKET_ERROR) {
            Log("setsockopt(TCP_NODELAY) 실패, 오류 코드 %d (계속 진행)", WSAGetLastError());
        }

        DWORD send_timeout = SEND_TIMEOUT_MS;
        if (setsockopt(client_sock, SOL_SOCKET, SO_SNDTIMEO,
                       reinterpret_cast<const char*>(&send_timeout), sizeof(send_timeout)) == SOCKET_ERROR) {
            Log("setsockopt(SO_SNDTIMEO) 실패, 오류 코드 %d (계속 진행)", WSAGetLastError());
        }

        const int id = OpenSession(client_sock, ip);
        if (id >= 0) {
            Log("[접속] %s:%d -> id %d", ip, port, id);
        }
        else if (id == -1) {
            Log("[접속 거절] %s:%d : 정원(%d명) 초과", ip, port, MAX_PLAYERS);
            RejectConnection(client_sock, JOIN_REJECT_FULL);
        }
    }

    return 0;
}

// 세션 미할당 소켓에 거절 패킷 전송 후 종료
void RejectConnection(SOCKET sock, uint8_t reason)
{
    SC_JOIN_REJECT_PACKET reject;
    reject.reason = reason;
    SendPacket(sock, &reject);
    shutdown(sock, SD_SEND);

    // 미수신 CS_HELLO로 인한 RST 전송 방지를 위해 상대 종료까지 최대 1초 수신 버림
    const ULONGLONG deadline = GetTickCount64() + 1000;
    char discard[64];
    while (GetTickCount64() < deadline &&
           WaitForSingleObject(g_hQuitEvent, 0) == WAIT_TIMEOUT) {
        fd_set readset;
        FD_ZERO(&readset);
        FD_SET(sock, &readset);
        timeval timeout = { 0, SELECT_TIMEOUT_MS * 1000 };

        const int ready = select(0, &readset, nullptr, nullptr, &timeout);
        if (ready == SOCKET_ERROR)
            break;
        if (ready > 0 && recv(sock, discard, sizeof(discard), 0) <= 0)
            break;
    }

    closesocket(sock);
}

void PushInput(int id, uint32_t gen, InputKind kind, const char* packet)
{
    InputMsg msg;
    msg.id = id;
    msg.gen = gen;
    msg.kind = kind;

    if (kind == InputKind::PACKET) {
        if (packet == nullptr) {
            Log("PushInput() : 패킷 없이 PACKET 입력을 넣으려 함 (id %d)", id);
            return;
        }

        PacketHeader header;
        memcpy(&header, packet, sizeof(header));
        const int size = header.size;
        if (size < static_cast<int>(sizeof(PacketHeader)) || size > MAX_PACKET_SIZE) {
            Log("PushInput() : 크기가 잘못된 패킷을 버림 (id %d, 종류 %d, %d바이트)", id, header.type, size);
            return;
        }
        memcpy(msg.packet, packet, size);
    }

    EnterCriticalSection(&g_inQueueCS);
    g_inQueue.push_back(msg);
    LeaveCriticalSection(&g_inQueueCS);
}

DWORD WINAPI RecvThread(LPVOID arg)
{
    const int id = static_cast<int>(reinterpret_cast<intptr_t>(arg));
    if (id < 0 || id >= MAX_PLAYERS)
        return 0;

    Session& s = g_sessions[id];
    EnterCriticalSection(&g_sessionCS);
    const SOCKET sock = s.sock;
    const uint32_t gen = s.gen;
    LeaveCriticalSection(&g_sessionCS);

    char buf[4096];
    int len = 0;
    bool receiving = true;
    // 접속 후 10초 내 CS_HELLO 수신 여부 확인 및 비정상 패킷 차단
    constexpr ULONGLONG JOIN_HELLO_TIMEOUT_MS = 10000;
    bool gotHello = false;
    const ULONGLONG helloDeadline = GetTickCount64() + JOIN_HELLO_TIMEOUT_MS;
    while (receiving && !s.closing.load() &&
           WaitForSingleObject(g_hQuitEvent, 0) == WAIT_TIMEOUT) {
        if (!gotHello && GetTickCount64() >= helloDeadline)
            break;

        fd_set readset;
        FD_ZERO(&readset);
        FD_SET(sock, &readset);
        timeval timeout = { 0, SELECT_TIMEOUT_MS * 1000 };
        const int ready = select(0, &readset, nullptr, nullptr, &timeout);

        if (s.closing.load() || WaitForSingleObject(g_hQuitEvent, 0) != WAIT_TIMEOUT)
            break;
        if (ready == SOCKET_ERROR)
            break;
        if (ready == 0)
            continue;

        const int received = recv(sock, buf + len, static_cast<int>(sizeof(buf)) - len, 0);
        if (received <= 0)
            break;
        len += received;

        while (!s.closing.load() && WaitForSingleObject(g_hQuitEvent, 0) == WAIT_TIMEOUT) {
            char packet[MAX_PACKET_SIZE] = {};
            const ExtractResult result = ExtractPacket(buf, len, packet);
            if (result == EXTRACT_INCOMPLETE)
                break;
            if (result == EXTRACT_INVALID) {
                receiving = false;
                break;
            }

            PacketHeader header;
            memcpy(&header, packet, sizeof(header));
            // 입장 전에는 CS_HELLO만, 입장 후에는 정의된 CS 패킷만 허용
            if (!gotHello) {
                if (header.type != CS_HELLO || header.size != sizeof(CS_HELLO_PACKET)) {
                    receiving = false;
                    break;
                }
                gotHello = true;
            }
            else if (header.type == CS_PING && header.size == sizeof(CS_PING_PACKET)) {
                continue;
            }
            else if ((header.type != CS_MOVE_PLAYER || header.size != sizeof(CS_MOVE_PLAYER_PACKET)) &&
                     (header.type != CS_BLOCK_CHANGE || header.size != sizeof(CS_BLOCK_CHANGE_PACKET))) {
                receiving = false;
                break;
            }
            PushInput(id, gen, InputKind::PACKET, packet);
        }
    }

    PushInput(id, gen, InputKind::LEAVE, nullptr);
    RequestDisconnect(id);
    return 0;
}

DWORD WINAPI SendThread(LPVOID arg)
{
    const int id = static_cast<int>(reinterpret_cast<intptr_t>(arg));
    if (id < 0 || id >= MAX_PLAYERS)
        return 0;

    Session& s = g_sessions[id];
    EnterCriticalSection(&g_sessionCS);
    const SOCKET sock = s.sock;
    LeaveCriticalSection(&g_sessionCS);

    const HANDLE events[] = { g_hQuitEvent, s.hSendEvent };
    std::vector<char> buffer;
    while (true) {
        if (!s.closing.load()) {
            const DWORD result = WaitForMultipleObjects(2, events, FALSE, INFINITE);
            if (result != WAIT_OBJECT_0 + 1)
                break;
        }
        if (WaitForSingleObject(g_hQuitEvent, 0) != WAIT_TIMEOUT)
            break;

        EnterCriticalSection(&s.sendCS);
        buffer.swap(s.sendBuf);
        LeaveCriticalSection(&s.sendCS);

        if (!buffer.empty() && !SendBuffer(sock, buffer.data(), static_cast<int>(buffer.size())))
            break;
        buffer.clear();

        // closing 상태여도 남은 송신 버퍼를 비운 뒤 종료
        if (s.closing.load()) {
            EnterCriticalSection(&s.sendCS);
            const bool empty = s.sendBuf.empty();
            LeaveCriticalSection(&s.sendCS);
            if (empty)
                break;
        }
    }

    RequestDisconnect(id);
    return 0;
}
