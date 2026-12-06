#include "server.h"
#include <chrono>
#include <cmath>
#include <map>
#include <string>
#include <tuple>
#include <deque>

constexpr int WORLD_MIN_XZ = -19 * 16;
constexpr int WORLD_MAX_XZ = 20 * 16;
constexpr int WORLD_HEIGHT = 128;

TickStats g_tickStats;

// 이하 게임 상태는 Logic 스레드 단독 접근
struct Player {
    bool        in_game = false;
    bool        has_moved = false;
    PlayerState state;

    std::deque<std::chrono::steady_clock::time_point> blockChangeTimes;
};

static Player players[MAX_PLAYERS];
static std::map<std::tuple<int32_t, int32_t, int32_t>, uint8_t> worldDiff;
static int32_t seed = 0;
static uint32_t tickNumber = 0;

struct SavedPosition {
    float x = 0.0f, y = 0.0f, z = 0.0f;
};
static std::map<std::string, SavedPosition> savedPositions;

// 새 접속자에게 입장 승인과 초기 블록, 기존 플레이어 목록 예약
void QueueJoinData(int id)
{
    uint32_t existing = 0;
    for (int i = 0; i < MAX_PLAYERS; ++i) {
        if (i != id && players[i].in_game)
            ++existing;
    }

    SC_JOIN_OK_PACKET join;
    join.id = static_cast<uint8_t>(id);
    join.seed = seed;
    join.tick_rate = SERVER_TICK_RATE;
    join.initial_packet_count = static_cast<uint32_t>(worldDiff.size()) + existing;
    if (players[id].has_moved) {
        join.has_saved_pos = 1;
        join.saved_x = players[id].state.x;
        join.saved_y = players[id].state.y;
        join.saved_z = players[id].state.z;
    }
    QueuePacket(id, &join);

    for (const auto& [pos, type] : worldDiff) {
        const auto& [x, y, z] = pos;

        SC_BLOCK_CHANGE_PACKET block;
        block.x = x;
        block.y = y;
        block.z = z;
        block.block_type = type;
        QueuePacket(id, &block);
    }

    for (int i = 0; i < MAX_PLAYERS; ++i) {
        if (i == id || !players[i].in_game)
            continue;

        SC_ADD_PLAYER_PACKET add;
        add.id = static_cast<uint8_t>(i);
        add.has_moved = players[i].has_moved ? 1 : 0;
        add.state = players[i].state;
        QueuePacket(id, &add);
    }
}

DWORD WINAPI LogicThread(LPVOID arg)
{
    seed = static_cast<int32_t>(reinterpret_cast<intptr_t>(arg));

    LARGE_INTEGER due;
    due.QuadPart = -10000LL * SERVER_TICK_MS;
    const HANDLE hTimer = CreateWaitableTimer(nullptr, FALSE, nullptr);
    if (hTimer == nullptr || !SetWaitableTimer(hTimer, &due, SERVER_TICK_MS, nullptr, nullptr, FALSE)) {
        Log("틱 타이머를 만들지 못함, 오류 코드 %lu : Logic 스레드를 끝냄", GetLastError());
        if (hTimer != nullptr)
            CloseHandle(hTimer);
        return 1;
    }

    const HANDLE events[] = { g_hQuitEvent, hTimer };
    std::vector<InputMsg> inputs;
    uint64_t totalUs = 0;
    uint32_t maxUs = 0;

    while (true) {
        const DWORD result = WaitForMultipleObjects(2, events, FALSE, INFINITE);
        if (result == WAIT_OBJECT_0)
            break;
        if (result != WAIT_OBJECT_0 + 1) {
            Log("WaitForMultipleObjects() 실패, 오류 코드 %lu : Logic 스레드를 끝냄", GetLastError());
            break;
        }
        const auto start = std::chrono::steady_clock::now();

        EnterCriticalSection(&g_inQueueCS);
        inputs.swap(g_inQueue);
        LeaveCriticalSection(&g_inQueueCS);

        for (const InputMsg& msg : inputs)
            ProcessInput(msg);
        inputs.clear();

        CleanupClients();
        BroadcastSnapshot(++tickNumber);

        const auto elapsed = std::chrono::steady_clock::now() - start;
        const uint32_t us = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count());
        totalUs += us;
        if (us > maxUs)
            maxUs = us;
        g_tickStats.avgUs = static_cast<uint32_t>(totalUs / tickNumber);
        g_tickStats.maxUs = maxUs;
        g_tickStats.tick = tickNumber;
    }

    CloseHandle(hTimer);
    return 0;
}

void ProcessInput(const InputMsg& msg)
{
    if (msg.id < 0 || msg.id >= MAX_PLAYERS)
        return;

    EnterCriticalSection(&g_sessionCS);
    const uint32_t gen = g_sessions[msg.id].gen;
    const SessionState state = g_sessions[msg.id].state;
    LeaveCriticalSection(&g_sessionCS);

    // 정리된 이전 세션의 지연 입력 무시
    if (msg.gen != gen || state == SessionState::FREE)
        return;

    if (msg.kind == InputKind::LEAVE) {
        HandleLeave(msg.id);
        return;
    }

    if (g_sessions[msg.id].closing.load())
        return;

    PacketHeader header;
    memcpy(&header, msg.packet, sizeof(header));
    switch (header.type) {
    case CS_HELLO:
        if (header.size == sizeof(CS_HELLO_PACKET) && state == SessionState::JOINING)
            HandleHello(msg.id, msg.packet);
        break;
    case CS_MOVE_PLAYER:
        if (header.size == sizeof(CS_MOVE_PLAYER_PACKET) && state == SessionState::PLAYING)
            HandleMove(msg.id, msg.packet);
        break;
    case CS_BLOCK_CHANGE:
        if (header.size == sizeof(CS_BLOCK_CHANGE_PACKET) && state == SessionState::PLAYING)
            HandleBlockChange(msg.id, msg.packet);
        break;
    default:
        break;
    }
}

void HandleHello(int id, const char* packet)
{
    CS_HELLO_PACKET hello;
    memcpy(&hello, packet, sizeof(hello));

    if (hello.version != PROTOCOL_VERSION) {
        SC_JOIN_REJECT_PACKET reject;
        reject.reason = JOIN_REJECT_VERSION;
        QueuePacket(id, &reject);
        RequestDisconnect(id);
        Log("[입장 거절] id %d : 프로토콜 버전 %d (서버 %d)", id, hello.version, PROTOCOL_VERSION);
        return;
    }

    char ip[INET_ADDRSTRLEN];
    EnterCriticalSection(&g_sessionCS);
    memcpy(ip, g_sessions[id].ip, sizeof(ip));
    LeaveCriticalSection(&g_sessionCS);

    // 같은 IP 재접속 시 이전 위치 복원
    Player& player = players[id];
    player = Player{};
    const auto saved = savedPositions.find(ip);
    const bool hasSaved = (saved != savedPositions.end());
    if (hasSaved) {
        player.state.x = saved->second.x;
        player.state.y = saved->second.y;
        player.state.z = saved->second.z;
        player.state.yaw = -90.0f;
        player.has_moved = true;
    }

    QueueJoinData(id);
    if (g_sessions[id].closing.load())
        return;
    player.in_game = true;

    SC_ADD_PLAYER_PACKET add;
    add.id = static_cast<uint8_t>(id);
    add.has_moved = player.has_moved ? 1 : 0;
    add.state = player.state;
    QueueToAll(&add, id);

    EnterCriticalSection(&g_sessionCS);
    g_sessions[id].state = SessionState::PLAYING;
    LeaveCriticalSection(&g_sessionCS);

    Log("[입장] id %d%s", id, hasSaved ? " : 저장 위치에서 시작" : "");
}

void HandleMove(int id, const char* packet)
{
    CS_MOVE_PLAYER_PACKET move;
    memcpy(&move, packet, sizeof(move));
    const PlayerState& s = move.state;

    constexpr float MAX_COORD_XZ = 10000.0f;
    constexpr float MIN_COORD_Y = -200.0f;
    constexpr float MAX_COORD_Y = 10000.0f;
    if (!std::isfinite(s.x) || !std::isfinite(s.y) || !std::isfinite(s.z) ||
        !std::isfinite(s.yaw) || !std::isfinite(s.pitch) ||
        std::abs(s.x) > MAX_COORD_XZ || std::abs(s.z) > MAX_COORD_XZ ||
        s.y < MIN_COORD_Y || s.y > MAX_COORD_Y)
        return;

    if (s.pitch < -89.0f || s.pitch > 89.0f || s.block_kind > 8 || s.flags > 2)
        return;

    players[id].state = s;
    players[id].state.yaw = std::remainder(s.yaw, 360.0f);
    players[id].has_moved = true;
}

void HandleLeave(int id)
{
    char ip[INET_ADDRSTRLEN];
    EnterCriticalSection(&g_sessionCS);
    memcpy(ip, g_sessions[id].ip, sizeof(ip));
    g_sessions[id].state = SessionState::CLOSING;
    LeaveCriticalSection(&g_sessionCS);

    Player& player = players[id];
    if (!player.in_game) {
        Log("[퇴장] id %d : 입장 전", id);
        return;
    }

    const bool saved = player.has_moved;
    if (saved)
        savedPositions[ip] = SavedPosition{ player.state.x, player.state.y, player.state.z };
    player = Player{};

    SC_REMOVE_PLAYER_PACKET remove;
    remove.id = static_cast<uint8_t>(id);
    QueueToAll(&remove, id);

    Log("[퇴장] id %d%s", id, saved ? " : 위치 저장" : "");
}

// 각 플레이어에게 자신을 제외한 다른 플레이어 상태 스냅샷 전송
void BroadcastSnapshot(uint32_t tick)
{
    for (int to = 0; to < MAX_PLAYERS; ++to) {
        if (!players[to].in_game)
            continue;

        SC_SNAPSHOT_PACKET snapshot;
        snapshot.tick = tick;
        for (int i = 0; i < MAX_PLAYERS; ++i) {
            if (i == to || !players[i].in_game || !players[i].has_moved)
                continue;

            if (snapshot.count == MAX_SNAPSHOT_PLAYERS) {
                snapshot.header.size = static_cast<uint16_t>(SNAPSHOT_BASE_SIZE + snapshot.count * sizeof(SnapshotEntry));
                QueuePacket(to, &snapshot);
                snapshot = SC_SNAPSHOT_PACKET{};
                snapshot.tick = tick;
            }

            SnapshotEntry& entry = snapshot.players[snapshot.count++];
            entry.id = static_cast<uint8_t>(i);
            entry.state = players[i].state;
        }

        snapshot.header.size = static_cast<uint16_t>(SNAPSHOT_BASE_SIZE + snapshot.count * sizeof(SnapshotEntry));
        QueuePacket(to, &snapshot);
    }
}

void HandleBlockChange(int id, const char* packet)
{
    CS_BLOCK_CHANGE_PACKET request{};
    memcpy(&request, packet, sizeof(request));

    // 거절된 요청도 클라이언트 예측 보정을 위해 완료 알림 전송
    SC_BLOCK_ACK_PACKET ack{};
    ack.seq = request.seq;

    const int32_t x = request.x;
    const int32_t y = request.y;
    const int32_t z = request.z;

    if (x < WORLD_MIN_XZ || x >= WORLD_MAX_XZ ||
        z < WORLD_MIN_XZ || z >= WORLD_MAX_XZ ||
        y < 0 || y >= WORLD_HEIGHT) {
        QueuePacket(id, &ack);
        return;
    }

    const auto pos = std::make_tuple(x, y, z);
    Player& player = players[id];

    constexpr uint8_t lastBlockType = 8;
    if (request.block_type > lastBlockType || !player.has_moved) {
        QueuePacket(id, &ack);
        return;
    }

    const PlayerState& state = player.state;
    constexpr double degreesToRadians = 3.14159265358979323846 / 180.0;
    const double yaw = state.yaw * degreesToRadians;
    const double eyeX = state.x + 0.22501 * std::cos(yaw);
    const double eyeY = state.y + (state.flags == 2 ? 1.27 : 1.62);
    const double eyeZ = state.z + 0.22501 * std::sin(yaw);

    const double dx = (x + 0.5) - eyeX;
    const double dy = (y + 0.5) - eyeY;
    const double dz = (z + 0.5) - eyeZ;
    constexpr double maxReach = 6.0;
    if (dx * dx + dy * dy + dz * dz > maxReach * maxReach) {
        QueuePacket(id, &ack);
        return;
    }

    // 설치 블록과 플레이어 충돌 박스 겹침 검사
    if (request.block_type != 0) {
        constexpr float playerHalfWidth = 0.27f;
        const float blockMinX = static_cast<float>(x);
        const float blockMinY = static_cast<float>(y);
        const float blockMinZ = static_cast<float>(z);
        const float blockMaxX = blockMinX + 1.0f;
        const float blockMaxY = blockMinY + 1.0f;
        const float blockMaxZ = blockMinZ + 1.0f;

        for (int i = 0; i < MAX_PLAYERS; ++i) {
            if (!players[i].in_game || !players[i].has_moved)
                continue;
            const PlayerState& target = players[i].state;
            const float targetHeight = (target.flags == 2) ? 1.5f : 1.8f;
            if (blockMinX < target.x + playerHalfWidth && blockMaxX > target.x - playerHalfWidth &&
                blockMinY < target.y + targetHeight && blockMaxY > target.y &&
                blockMinZ < target.z + playerHalfWidth && blockMaxZ > target.z - playerHalfWidth) {
                QueuePacket(id, &ack);
                return;
            }
        }
    }

    // 최근 1초간 승인한 블록 변경 횟수 제한
    const auto now = std::chrono::steady_clock::now();
    auto& times = player.blockChangeTimes;
    while (!times.empty() && now - times.front() >= std::chrono::seconds(1))
        times.pop_front();

    constexpr size_t maxChangesPerSecond = 10;
    if (times.size() >= maxChangesPerSecond) {
        QueuePacket(id, &ack);
        return;
    }

    times.push_back(now);
    worldDiff[pos] = request.block_type;

    SC_BLOCK_CHANGE_PACKET result{};
    result.x = x;
    result.y = y;
    result.z = z;
    result.block_type = request.block_type;
    QueueToAll(&result, -1);
    QueuePacket(id, &ack);
}
