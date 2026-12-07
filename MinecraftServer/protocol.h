#ifndef PROTOCOL_H
#define PROTOCOL_H

#include <winsock2.h>
#include <cstdint>
#include <cstring>

#pragma comment(lib, "ws2_32.lib")

constexpr uint16_t SERVER_PORT = 9000;
constexpr uint8_t INVALID_PLAYER_ID = 255;
constexpr int MAX_PACKET_SIZE = 512;

constexpr uint16_t PROTOCOL_VERSION = 5;
constexpr uint8_t SERVER_TICK_RATE = 20;
constexpr int SERVER_TICK_MS = 1000 / SERVER_TICK_RATE;

// 패킷 종류 (CS_: 클라이언트 -> 서버, SC_: 서버 -> 클라이언트, 0은 미초기화 버퍼 구분용)
enum PacketType : uint8_t {
    CS_MOVE_PLAYER   = 1,  // 위치, 시선, 든 블록, 이동 모드, 스윙 번호 전달
    CS_BLOCK_CHANGE  = 2,  // 블록 설치 및 파괴 요청

    SC_JOIN_OK       = 3,  // 입장 승인 및 내 ID, 월드 시드, 초기 패킷 수, 저장 위치 전달
    SC_ADD_PLAYER    = 4,  // 원격 플레이어 입장 알림
    SC_REMOVE_PLAYER = 5,  // 원격 플레이어 퇴장 알림
    SC_BLOCK_CHANGE  = 7,  // 확정된 블록 변경 결과 전달

    CS_HELLO         = 8,  // 접속 직후 프로토콜 버전 전달
    SC_JOIN_REJECT   = 9,  // 입장 거절 사유 전달
    SC_SNAPSHOT      = 10, // 틱 단위 원격 플레이어 상태 묶음 전달
    CS_PING          = 11, // 연결 유지 확인용 핑 전송
    SC_BLOCK_ACK     = 12, // 블록 변경 요청 처리 완료 알림
};

enum JoinRejectReason : uint8_t {
    JOIN_REJECT_FULL    = 1,
    JOIN_REJECT_VERSION = 2,
};

// 패킷 바이트 레이아웃 고정을 위한 1바이트 정렬
#pragma pack(push, 1)

struct PacketHeader {
    uint16_t size; // 헤더 포함 전체 바이트 수
    uint8_t  type; // PacketType 값
};

struct PlayerState {
    float x = 0.0f, y = 0.0f, z = 0.0f; // 발 위치 월드 좌표
    float yaw = 0.0f;                   // camera.Yaw (도 단위)
    float pitch = 0.0f;                 // camera.Pitch (도 단위, -89~89)
    uint8_t block_kind = 0;             // Character::blocks 슬롯 번호 (0~8)
    uint8_t flags = 0;                  // 이동 모드 (0=걷기, 1=달리기, 2=웅크리기)
    uint8_t swing_seq = 0;              // 팔 휘두르기 시작 번호
};

struct CS_MOVE_PLAYER_PACKET {
    PacketHeader header = { sizeof(CS_MOVE_PLAYER_PACKET), CS_MOVE_PLAYER };
    PlayerState state;
};

struct CS_BLOCK_CHANGE_PACKET {
    PacketHeader header = { sizeof(CS_BLOCK_CHANGE_PACKET), CS_BLOCK_CHANGE };
    int32_t x = 0;
    int32_t y = 0;
    int32_t z = 0;
    uint8_t block_type = 0; // BlockType 값 (파괴는 AIR)
    uint32_t seq = 0;       // 요청 식별용 순번
};

struct SC_JOIN_OK_PACKET {
    PacketHeader header = { sizeof(SC_JOIN_OK_PACKET), SC_JOIN_OK };
    uint8_t id = 0;
    int32_t seed = 0;
    uint8_t tick_rate = SERVER_TICK_RATE;
    uint32_t initial_packet_count = 0; // 뒤따르는 초기 동기화 패킷 총개수
    uint8_t has_saved_pos = 0;         // 재접속 저장 위치 유무 (0 또는 1)
    float saved_x = 0.0f, saved_y = 0.0f, saved_z = 0.0f;
};

struct SC_ADD_PLAYER_PACKET {
    PacketHeader header = { sizeof(SC_ADD_PLAYER_PACKET), SC_ADD_PLAYER };
    uint8_t id = 0;
    uint8_t has_moved = 0; // state 유효 여부 (0이면 기본 스폰 위치 사용)
    PlayerState state;
};

struct SnapshotEntry {
    uint8_t id = 0;
    PlayerState state;
};

constexpr uint16_t SNAPSHOT_BASE_SIZE =
    sizeof(PacketHeader) + sizeof(uint32_t) + sizeof(uint8_t);
constexpr int MAX_SNAPSHOT_PLAYERS =
    (MAX_PACKET_SIZE - SNAPSHOT_BASE_SIZE) / static_cast<int>(sizeof(SnapshotEntry));

// 가변 길이 패킷 (header.size = SNAPSHOT_BASE_SIZE + count * sizeof(SnapshotEntry))
struct SC_SNAPSHOT_PACKET {
    PacketHeader header = {
        SNAPSHOT_BASE_SIZE,
        SC_SNAPSHOT
    };

    uint32_t tick = 0;
    uint8_t count = 0;
    SnapshotEntry players[MAX_SNAPSHOT_PLAYERS]{};
};

struct SC_REMOVE_PLAYER_PACKET {
    PacketHeader header = { sizeof(SC_REMOVE_PLAYER_PACKET), SC_REMOVE_PLAYER };
    uint8_t id = 0;
};

struct SC_BLOCK_CHANGE_PACKET {
    PacketHeader header = { sizeof(SC_BLOCK_CHANGE_PACKET), SC_BLOCK_CHANGE };
    int32_t x = 0;
    int32_t y = 0;
    int32_t z = 0;
    uint8_t block_type = 0;
};

struct CS_HELLO_PACKET {
    PacketHeader header = {
        sizeof(CS_HELLO_PACKET),
        CS_HELLO
    };

    uint16_t version = PROTOCOL_VERSION;
};

struct SC_JOIN_REJECT_PACKET {
    PacketHeader header = {
        sizeof(SC_JOIN_REJECT_PACKET),
        SC_JOIN_REJECT
    };

    uint8_t reason = 0; // JoinRejectReason 값
};

struct CS_PING_PACKET {
    PacketHeader header = {
        sizeof(CS_PING_PACKET),
        CS_PING
    };
};

struct SC_BLOCK_ACK_PACKET {
    PacketHeader header = {
        sizeof(SC_BLOCK_ACK_PACKET),
        SC_BLOCK_ACK
    };

    uint32_t seq = 0; // 처리 완료한 블록 요청 번호
};

#pragma pack(pop)

static_assert(sizeof(PacketHeader) == 3, "PacketHeader must be 3 bytes");
static_assert(sizeof(PlayerState) == 23, "PlayerState must be 23 bytes");
static_assert(sizeof(CS_MOVE_PLAYER_PACKET) == 26, "CS_MOVE_PLAYER_PACKET must be 26 bytes");
static_assert(sizeof(CS_BLOCK_CHANGE_PACKET) == 20, "CS_BLOCK_CHANGE_PACKET must be 20 bytes");
static_assert(sizeof(SC_JOIN_OK_PACKET) == 26, "SC_JOIN_OK_PACKET must be 26 bytes");
static_assert(sizeof(SC_ADD_PLAYER_PACKET) == 28, "SC_ADD_PLAYER_PACKET must be 28 bytes");
static_assert(sizeof(SC_REMOVE_PLAYER_PACKET) == 4, "SC_REMOVE_PLAYER_PACKET must be 4 bytes");
static_assert(sizeof(SC_BLOCK_CHANGE_PACKET) == 16, "SC_BLOCK_CHANGE_PACKET must be 16 bytes");
static_assert(sizeof(SC_ADD_PLAYER_PACKET) <= MAX_PACKET_SIZE, "every packet must fit in MAX_PACKET_SIZE");
static_assert(sizeof(CS_HELLO_PACKET) == 5, "CS_HELLO_PACKET must be 5 bytes");
static_assert(sizeof(SC_JOIN_REJECT_PACKET) == 4, "SC_JOIN_REJECT_PACKET must be 4 bytes");
static_assert(sizeof(SnapshotEntry) == 24, "SnapshotEntry must be 24 bytes");
static_assert(SNAPSHOT_BASE_SIZE == 8, "Snapshot base size must be 8 bytes");
static_assert(MAX_SNAPSHOT_PLAYERS >= 1 && MAX_SNAPSHOT_PLAYERS <= 255, "MAX_SNAPSHOT_PLAYERS out of range");
static_assert(sizeof(SC_SNAPSHOT_PACKET) == SNAPSHOT_BASE_SIZE + sizeof(SnapshotEntry) * MAX_SNAPSHOT_PLAYERS,
    "SC_SNAPSHOT_PACKET size mismatch");
static_assert(sizeof(SC_SNAPSHOT_PACKET) <= MAX_PACKET_SIZE, "SC_SNAPSHOT_PACKET exceeds MAX_PACKET_SIZE");
static_assert(sizeof(CS_PING_PACKET) == 3, "CS_PING_PACKET must be 3 bytes");
static_assert(sizeof(SC_BLOCK_ACK_PACKET) == 7, "SC_BLOCK_ACK_PACKET must be 7 bytes");

enum ExtractResult {
    EXTRACT_INCOMPLETE,
    EXTRACT_COMPLETE,
    EXTRACT_INVALID,
};

// 수신 버퍼에서 완성된 패킷 하나를 out으로 추출하고 남은 바이트를 앞으로 이동
inline ExtractResult ExtractPacket(char* buf, int& len, char* out)
{
    if (len < static_cast<int>(sizeof(PacketHeader)))
        return EXTRACT_INCOMPLETE;

    PacketHeader header;
    memcpy(&header, buf, sizeof(header));
    const int size = header.size;

    if (size < static_cast<int>(sizeof(PacketHeader)) || size > MAX_PACKET_SIZE) {
        len = 0;
        return EXTRACT_INVALID;
    }

    if (len < size)
        return EXTRACT_INCOMPLETE;

    memcpy(out, buf, size);
    len -= size;
    memmove(buf, buf + size, len);
    return EXTRACT_COMPLETE;
}

// 버퍼 전체 바이트를 끝까지 전송하고 성공 여부 반환
inline bool SendBuffer(SOCKET sock, const void* buffer, int len)
{
    if (len < 0 || (buffer == nullptr && len > 0))
        return false;

    const char* data = static_cast<const char*>(buffer);
    int sent = 0;
    while (sent < len) {
        const int result = send(sock, data + sent, len - sent, 0);
        if (result <= 0)
            return false;
        sent += result;
    }
    return true;
}

// 패킷 헤더의 size만큼 전체 전송하고 성공 여부 반환
inline bool SendPacket(SOCKET sock, const void* packet)
{
    PacketHeader header;
    memcpy(&header, packet, sizeof(header));
    const int size = header.size;

    if (size < static_cast<int>(sizeof(PacketHeader)) || size > MAX_PACKET_SIZE)
        return false;

    const char* data = static_cast<const char*>(packet);
    int sent = 0;
    while (sent < size) {
        const int result = send(sock, data + sent, size - sent, 0);
        if (result <= 0)
            return false;
        sent += result;
    }
    return true;
}

#endif
