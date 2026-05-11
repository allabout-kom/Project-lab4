//B3第二次修改，在merge之前
#include "protocol.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <BaseTsd.h>
typedef SSIZE_T ssize_t;
#ifndef GetTickCount64
WINBASEAPI ULONGLONG WINAPI GetTickCount64(VOID);
#endif

// 计算校验和
uint16_t calculate_checksum(const void* data, size_t length) {
    const uint16_t* words = (const uint16_t*)data;
    size_t word_count = length / 2;
    uint32_t sum = 0;
  
    for (size_t i = 0; i < word_count; i++) {
        sum += words[i];
    }
    
    // 万一是奇数呢
    if (length % 2) {
        sum += ((const uint8_t*)data)[length - 1] << 8;
    }
    
    // 折叠进位
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    
    return ~sum;
}

// 验证校验和
bool verify_checksum(const Packet* packet) {
    uint16_t received_checksum = packet->header.checksum;
    size_t packet_size = sizeof(PacketHeader) + packet->header.length;
    if (packet_size > sizeof(Packet)) {
        packet_size = sizeof(Packet);
    }
    
    // 创建临时副本，因为要把校验和字段变0
    uint8_t* temp_buffer = (uint8_t*)malloc(packet_size);
    if (!temp_buffer) {
        return false;
    }
    
    memcpy(temp_buffer, packet, packet_size);
    // 将校验和字段置0
    ((PacketHeader*)temp_buffer)->checksum = 0;
    
    uint16_t calculated_checksum = calculate_checksum(temp_buffer, packet_size);
    free(temp_buffer);
    
    bool result = (received_checksum == calculated_checksum);
    
    return result;
}

// 构建数据包
void build_packet(Packet* packet, PacketType type, uint32_t seq_num, 
                  uint32_t ack_num, uint16_t window_size, 
                  const uint8_t* data, uint16_t data_len) {
    memset(packet, 0, sizeof(Packet));
    
    packet->header.seq_num = seq_num;
    packet->header.ack_num = ack_num;
    packet->header.window_size = window_size;
    packet->header.type = type;
    packet->header.length = data_len;
    
    // 设置标志位
    if (type == PKT_SYN || type == PKT_SYN_ACK) {
        packet->header.flags |= FLAG_SYN;
    }
    if (type == PKT_ACK || type == PKT_SYN_ACK || type == PKT_FIN_ACK) {
        packet->header.flags |= FLAG_ACK;
    }
    if (type == PKT_FIN || type == PKT_FIN_ACK) {
        packet->header.flags |= FLAG_FIN;
    }
    
    if (data && data_len > 0) {
        if (data_len > MAX_PAYLOAD_SIZE) {
            data_len = MAX_PAYLOAD_SIZE;
        }
        memcpy(packet->data, data, data_len);
    }
    
    // 计算校验和
    packet->header.checksum = 0;
    packet->header.checksum = calculate_checksum(packet, 
        sizeof(PacketHeader) + data_len);
    
}

// 打印数据包信息
void print_packet_info(const Packet* packet, const char* prefix) {
    const char* type_str[] = {
        "SYN", "SYN-ACK", "DATA", "ACK", "FIN", "FIN-ACK"
    };
    
    printf("[%s] Type: %s, Seq: %u, Ack: %u, Win: %u, Len: %u\n",
           prefix,
           type_str[packet->header.type],
           packet->header.seq_num,
           packet->header.ack_num,
           packet->header.window_size,
           packet->header.length);
}

// 获取当前时间
uint64_t get_current_time_ms() {
    // 使用QueryPerformanceCounter获得更高精度的时间
    static LARGE_INTEGER frequency = {0};
    static LARGE_INTEGER start_time = {0};
    static BOOL initialized = FALSE;

    if (!initialized) {
        QueryPerformanceFrequency(&frequency);
        QueryPerformanceCounter(&start_time);
        initialized = TRUE;
    }

    LARGE_INTEGER current_time;
    QueryPerformanceCounter(&current_time);

    // 计算从程序启动开始的时间（毫秒）
    return (uint64_t)((current_time.QuadPart - start_time.QuadPart) * 1000 / frequency.QuadPart);
}

// 休眠指定毫秒
void sleep_ms(unsigned int ms) {
    Sleep(ms);
}

// 判断序列号是否在窗口内
bool is_in_window(uint32_t seq, uint32_t window_start, uint32_t window_size) {
    // 对于大序列号空间，简化处理
    if (window_start <= seq && seq < window_start + window_size) {
        return true;
    }
    // 处理可能的回绕情况（虽然对于正常文件传输不太可能）
    if (window_start + window_size > MAX_SEQ_NUM) {
        return (seq >= window_start) ||
               (seq < (window_start + window_size - MAX_SEQ_NUM - 1));
    }
    return false;
}

// 判断序列号是否在窗口之前
bool is_before_window(uint32_t seq, uint32_t window_start) {
    if (window_start > MAX_SEQ_NUM / 2) {
        // 处理回绕
        return (seq < window_start && seq > MAX_SEQ_NUM / 2);
    }
    return seq < window_start;
}

