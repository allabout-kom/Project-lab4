//在这里增加注释作为对B3文件的修改。

#ifndef PROTOCOL_H
#define PROTOCOL_H

#include <stdint.h>
#include <stdbool.h>

// 协议常量定义
#define MAX_PAYLOAD_SIZE 1024        // 最大载荷大小
#define MAX_WINDOW_SIZE 64           // 最大窗口大小
#define DEFAULT_WINDOW_SIZE 16       // 默认窗口大小
#define TIMEOUT_MS 1000              // 超时时间（毫秒）
#define MAX_RETRIES 5                // 最大重传次数
#define INITIAL_RTT 100              // 初始RTT（毫秒）
#define MAX_SEQ_NUM 4294967295U       // 最大序列号 (2^32-1, 4GB)

// 数据包类型
typedef enum {
    PKT_SYN = 0,        // 同步包（建立连接）
    PKT_SYN_ACK = 1,    // 同步确认包
    PKT_DATA = 2,       // 数据包
    PKT_ACK = 3,        // 确认包
    PKT_FIN = 4,        // 结束包（关闭连接）
    PKT_FIN_ACK = 5     // 结束确认包
} PacketType;

// 数据包头部结构（共16字节，确保字节对齐）
#pragma pack(push, 1)
typedef struct {
    uint32_t seq_num;           // 序列号（4字节）
    uint32_t ack_num;           // 确认号（4字节）
    uint16_t window_size;       // 接收窗口大小（2字节）
    uint16_t checksum;          // 校验和（2字节）
    uint8_t type;               // 包类型（1字节）
    uint8_t flags;              // 标志位（1字节）
    uint16_t length;            // 数据长度（2字节）
} PacketHeader;
#pragma pack(pop)

// 数据包结构
typedef struct {
    PacketHeader header;
    uint8_t data[MAX_PAYLOAD_SIZE];
} Packet;

// SACK块结构（用于选择确认）
typedef struct {
    uint32_t start_seq;         // 起始序列号
    uint32_t end_seq;           // 结束序列号（不包含）
} SACKBlock;

// 扩展ACK包（包含SACK信息）
typedef struct {
    PacketHeader header;
    uint8_t sack_count;         // SACK块数量
    SACKBlock sacks[4];         // 最多4个SACK块
} ExtendedACK;

// 标志位定义
#define FLAG_SYN 0x01
#define FLAG_ACK 0x02
#define FLAG_FIN 0x04
#define FLAG_SACK 0x08

// RENO拥塞控制状态
typedef enum {
    SLOW_START = 0,
    CONGESTION_AVOIDANCE = 1,
    FAST_RECOVERY = 2
} CongestionState;

// 连接状态
typedef enum {
    CLOSED = 0,
    LISTEN = 1,
    SYN_SENT = 2,
    SYN_RECEIVED = 3,
    ESTABLISHED = 4,
    FIN_WAIT_1 = 5,
    FIN_WAIT_2 = 6,
    CLOSE_WAIT = 7,
    CLOSING = 8,
    LAST_ACK = 9,
    TIME_WAIT = 10
} ConnectionState;

// 发送窗口中的包信息
typedef struct {
    Packet packet;
    uint32_t seq_num;
    bool acked;
    bool retransmitted;
    uint64_t send_time;         // 发送时间（毫秒）
    int retry_count;
} SendWindowEntry;

// 接收窗口中的包信息
typedef struct {
    Packet packet;
    bool received;
    uint32_t seq_num;
} RecvWindowEntry;

// 统计信息
typedef struct {
    uint64_t total_bytes_sent;
    uint64_t total_bytes_received;
    uint64_t total_packets_sent;
    uint64_t total_packets_received;
    uint64_t retransmissions;
    uint64_t start_time;
    uint64_t end_time;
} Statistics;

// 函数声明
uint16_t calculate_checksum(const void* data, size_t length);
bool verify_checksum(const Packet* packet);
void build_packet(Packet* packet, PacketType type, uint32_t seq_num, 
                  uint32_t ack_num, uint16_t window_size, 
                  const uint8_t* data, uint16_t data_len);
void print_packet_info(const Packet* packet, const char* prefix);

#endif // PROTOCOL_H

