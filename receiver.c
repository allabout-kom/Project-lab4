//B3第二次修改，在merge之前
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <signal.h>

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <BaseTsd.h>
typedef SSIZE_T ssize_t;
#define CLOSESOCKET closesocket
#define SOCKET_TYPE SOCKET
#define INVALID_SOCKET_VALUE INVALID_SOCKET

#include "protocol.h"
#include "utils.c"

#define SENDTO(sock, buf, len, flags, to, tolen) \
    sendto((sock), (const char*)(buf), (int)(len), (flags), (const struct sockaddr*)(to), (int)(tolen))
#define RECVFROM(sock, buf, len, flags, from, fromlen) \
    recvfrom((sock), (char*)(buf), (int)(len), (flags), (struct sockaddr*)(from), (int*)(fromlen))

#define BUFFER_SIZE 65536

// 全局变量
SOCKET_TYPE sockfd = INVALID_SOCKET_VALUE;
struct sockaddr_in server_addr, client_addr;
socklen_t addr_len = sizeof(client_addr);
ConnectionState conn_state = CLOSED;
uint32_t expected_seq = 0;
uint32_t cumulative_ack = 0;  // 累积确认号
uint16_t window_size = DEFAULT_WINDOW_SIZE;
RecvWindowEntry recv_window[MAX_WINDOW_SIZE];
uint8_t file_buffer[BUFFER_SIZE];
size_t file_buffer_size = 0;
Statistics stats = {0};
FILE* output_file = NULL;
bool wsa_initialized = false;

// 信号处理
void cleanup(int sig) {
    (void)sig;
    if (output_file) {
        fclose(output_file);
    }
    if (sockfd != INVALID_SOCKET_VALUE) {
        CLOSESOCKET(sockfd);
    }
    if (wsa_initialized) {
        WSACleanup();
        wsa_initialized = false;
    }
    exit(0);
}

// 初始化接收窗口
void init_recv_window() {
    for (int i = 0; i < MAX_WINDOW_SIZE; i++) {
        recv_window[i].received = false;
        recv_window[i].seq_num = 0;
    }
}

// 查找接收窗口中的位置
int find_recv_window_slot(uint32_t seq_num) {
    for (int i = 0; i < window_size; i++) {
        if (recv_window[i].seq_num == seq_num) {
            return i;
        }
    }
    return -1;
}

// 处理接收到的数据包
void process_data_packet(const Packet* packet) {
    uint32_t seq = packet->header.seq_num;
    uint16_t data_len = packet->header.length;

    // 检查是否在接收窗口内（窗口大小以包为单位，但序列号以字节为单位）
    // 将窗口大小转换为字节：window_size个包，每个包最大MAX_PAYLOAD_SIZE字节
    uint32_t window_size_bytes = window_size * MAX_PAYLOAD_SIZE;
    if (!is_in_window(seq, expected_seq, window_size_bytes)) {
        // 序列号不在窗口内，发送ACK但不处理数据
        printf("Packet seq %u out of window [%u, %u)\n",
               seq, expected_seq, expected_seq + window_size_bytes);
        return;
    }

    // 检查是否已经接收过
    int slot = find_recv_window_slot(seq);
    if (slot >= 0 && recv_window[slot].received) {
        // 重复包，发送ACK
        printf("Duplicate packet seq %u\n", seq);
        return;
    }

    // 存储到接收窗口
    if (slot < 0) {
        // 找到空闲位置
        for (int i = 0; i < window_size; i++) {
            if (!recv_window[i].received) {
                slot = i;
                recv_window[slot].seq_num = seq;
                break;
            }
        }
    }

    if (slot >= 0) {
        memcpy(&recv_window[slot].packet, packet, sizeof(Packet));
        recv_window[slot].received = true;
        stats.total_bytes_received += data_len;
        stats.total_packets_received++;
    }

    // 检查是否可以交付数据（按序）
    while (true) {
        bool found = false;
        for (int i = 0; i < window_size; i++) {
            if (recv_window[i].received &&
                recv_window[i].seq_num == expected_seq) {
                // 找到期望的包，写入文件
                Packet* pkt = &recv_window[i].packet;
                if (output_file && pkt->header.length > 0) {
                    fwrite(pkt->data, 1, pkt->header.length, output_file);
                    file_buffer_size += pkt->header.length;
                }

                // 更新期望序列号
                expected_seq += pkt->header.length;

                // 清除该位置
                recv_window[i].received = false;
                found = true;
                break;
            }
        }
        if (!found) break;
    }

    // 更新累积确认号为当前期望的序列号
    cumulative_ack = expected_seq;
}

// 构建SACK信息
void build_sack_ack(Packet* ack_packet, uint32_t ack_num) {
    // 先构建基本的ACK包
    build_packet(ack_packet, PKT_ACK, 0, ack_num,
                 window_size, NULL, 0);

    // 构建完整的SACK信息
    ExtendedACK* ext_ack = (ExtendedACK*)ack_packet;
    ext_ack->sack_count = 0;

    // 扫描接收窗口，找到所有乱序接收的包块
    uint32_t current_start = 0;
    uint32_t current_end = 0;

    for (int i = 0; i < window_size && ext_ack->sack_count < 4; i++) {
        if (recv_window[i].received && recv_window[i].seq_num > ack_num) {
            uint32_t seq_start = recv_window[i].seq_num;
            uint32_t seq_end = seq_start + MAX_PAYLOAD_SIZE;

            // 检查是否可以合并到当前块
            if (current_start == 0) {
                // 开始新块
                current_start = seq_start;
                current_end = seq_end;
            } else if (seq_start == current_end) {
                // 连续块，扩展当前块
                current_end = seq_end;
            } else {
                // 保存当前块，开始新块
                ext_ack->sacks[ext_ack->sack_count].start_seq = current_start;
                ext_ack->sacks[ext_ack->sack_count].end_seq = current_end;
                ext_ack->sack_count++;

                current_start = seq_start;
                current_end = seq_end;
            }
        }
    }

    // 保存最后一个块
    if (current_start != 0 && ext_ack->sack_count < 4) {
        ext_ack->sacks[ext_ack->sack_count].start_seq = current_start;
        ext_ack->sacks[ext_ack->sack_count].end_seq = current_end;
        ext_ack->sack_count++;
    }

    if (ext_ack->sack_count > 0) {
        ack_packet->header.flags |= FLAG_SACK;
        printf("Built SACK with %d blocks\n", ext_ack->sack_count);
        for (int i = 0; i < ext_ack->sack_count; i++) {
            printf("  SACK block %d: [%u, %u)\n", i,
                   ext_ack->sacks[i].start_seq, ext_ack->sacks[i].end_seq);
        }
    }

    // 重新计算校验和（包括ExtendedACK的数据）
    ack_packet->header.checksum = 0;
    ack_packet->header.checksum = calculate_checksum(ack_packet,
        sizeof(PacketHeader) + sizeof(uint8_t) + ext_ack->sack_count * sizeof(SACKBlock));
}

// 发送ACK包
void send_ack(uint32_t ack_num) {
    Packet ack_packet;
    build_sack_ack(&ack_packet, ack_num);
    
    ssize_t sent = SENDTO(sockfd, &ack_packet, sizeof(PacketHeader), 0,
                          (struct sockaddr*)&client_addr, addr_len);
    if (sent < 0) {
        perror("sendto ACK failed");
    } else {
        print_packet_info(&ack_packet, "SEND ACK");
    }
}

// 处理SYN包（建立连接）
void handle_syn(const Packet* packet __attribute__((unused))) {
    if (conn_state == LISTEN || conn_state == CLOSED) {
        printf("Received SYN, sending SYN-ACK\n");
        
        Packet syn_ack;
        build_packet(&syn_ack, PKT_SYN_ACK, 0, 0, window_size, NULL, 0);
        
        ssize_t sent = SENDTO(sockfd, &syn_ack, sizeof(PacketHeader), 0,
                              (struct sockaddr*)&client_addr, addr_len);
        if (sent >= 0) {
            conn_state = SYN_RECEIVED;
            expected_seq = 0;
            cumulative_ack = 0;
            init_recv_window();
            stats.start_time = get_current_time_ms();
            printf("Connection established\n");
        }
    }
}

// 处理FIN包（关闭连接）
void handle_fin(const Packet* packet) {
    if (conn_state == ESTABLISHED) {
        printf("Received FIN, sending FIN-ACK and my FIN...\n");

        // 第一步：发送FIN-ACK确认对方的FIN
        Packet fin_ack;
        build_packet(&fin_ack, PKT_FIN_ACK, 0, packet->header.seq_num + 1,
                     window_size, NULL, 0);

        SENDTO(sockfd, &fin_ack, sizeof(PacketHeader), 0,
               (struct sockaddr*)&client_addr, addr_len);

        conn_state = CLOSE_WAIT;  // 进入CLOSE_WAIT状态

        // 第二步：发送自己的FIN
        Packet my_fin;
        build_packet(&my_fin, PKT_FIN, expected_seq, 0, window_size, NULL, 0);

        printf("Sending my FIN...\n");
        SENDTO(sockfd, &my_fin, sizeof(PacketHeader), 0,
               (struct sockaddr*)&client_addr, addr_len);

        conn_state = LAST_ACK;  // 等待最后的ACK

        // 第三步：等待最后的ACK
        // 注意：这里简化了处理，实际会在主循环中处理最后的ACK

        printf("Four-way handshake initiated\n");

    } else if (conn_state == CLOSE_WAIT) {
        // 如果再次收到FIN，可能需要重新处理
        printf("Received additional FIN in CLOSE_WAIT state\n");
    }
}

// 主接收循环
void receive_loop() {
    while (1) {
        Packet recv_packet;  // 每次循环都重新声明
        memset(&recv_packet, 0xFF, sizeof(Packet));  // 初始化为0xFF以便调试
        
        ssize_t recv_len = RECVFROM(sockfd, &recv_packet, sizeof(Packet), 0,
                                     (struct sockaddr*)&client_addr, &addr_len);
        
        if (recv_len < 0) {
            perror("recvfrom failed");
            continue;
        }
        
        if (recv_len == 0) {
            printf("recvfrom returned 0 bytes\n");
            continue;
        }
        
        if (recv_len < (ssize_t)sizeof(PacketHeader)) {
            printf("Received packet too small\n");
            continue;
        }
        
        // 检查数据包长度是否匹配（允许控制包只有头部）
        size_t expected_len = sizeof(PacketHeader) + recv_packet.header.length;
        if (recv_len < (ssize_t)sizeof(PacketHeader)) {
            printf("Packet too small: received %zd bytes\n", recv_len);
            continue;
        }
        
        // 如果接收到的数据小于期望长度，可能是控制包（只有头部）
        if (recv_len < (ssize_t)expected_len) {
            // 控制包，只有头部，这是正常的
            if (recv_packet.header.length == 0) {
                expected_len = sizeof(PacketHeader);
            } else {
                printf("Packet incomplete: received %zd, expected %zu\n", 
                       recv_len, expected_len);
                continue;
            }
        }
        
        
        // 清零未使用的部分（如果接收到的数据小于Packet结构）
        if (recv_len < (ssize_t)sizeof(Packet)) {
            memset((uint8_t*)&recv_packet + recv_len, 0, 
                   sizeof(Packet) - recv_len);
        }
        
        // 接收端不应该接收ACK包，直接跳过（在验证校验和之前）
        // 这样可以避免对ACK包进行校验和验证
        if (recv_packet.header.type == PKT_ACK) {
            continue;  // 静默跳过，不打印错误
        }
        
        // 验证校验和
        if (!verify_checksum(&recv_packet)) {
            // 如果校验和失败，可能是损坏的包，直接丢弃
            continue;  // 不再打印错误，减少输出噪音
        }
        
        print_packet_info(&recv_packet, "RECV");
        
        // 根据包类型处理
        switch (recv_packet.header.type) {
            case PKT_SYN:
                handle_syn(&recv_packet);
                break;

            case PKT_DATA:
                if (conn_state == ESTABLISHED || conn_state == SYN_RECEIVED) {
                    if (conn_state == SYN_RECEIVED) {
                        conn_state = ESTABLISHED;
                    }
                    process_data_packet(&recv_packet);
                    send_ack(cumulative_ack);
                }
                break;

            case PKT_FIN:
                handle_fin(&recv_packet);
                break;

            case PKT_FIN_ACK:
                if (conn_state == LAST_ACK) {
                    printf("Received final FIN-ACK, connection fully closed\n");
                    conn_state = CLOSED;
                    stats.end_time = get_current_time_ms();

                    // 打印统计信息
                    uint64_t duration = stats.end_time - stats.start_time;
                    double throughput = 0;
                    if (duration > 0) {
                        throughput = (double)stats.total_bytes_received * 8.0 / duration; // Kbps
                    }

                    printf("\n=== Transfer Statistics ===\n");
                    printf("Total bytes received: %llu\n", (unsigned long long)stats.total_bytes_received);
                    printf("Total packets received: %llu\n", (unsigned long long)stats.total_packets_received);
                    printf("Transfer time: %llu ms\n", (unsigned long long)duration);
                    printf("Average throughput: %.2f Kbps\n", throughput);
                    printf("==========================\n");

                    if (output_file) {
                        fclose(output_file);
                        output_file = NULL;
                    }

                    return;  // 退出接收循环
                }
                break;

            default:
                printf("Unknown packet type: %d\n", recv_packet.header.type);
                break;
        }
    }
}

int main(int argc, char* argv[]) {
    if (argc < 3) {
        printf("Usage: %s <port> <output_file> [window_size]\n", argv[0]);
        exit(1);
    }
    
    int port = atoi(argv[1]);
    const char* output_filename = argv[2];
    
    if (argc >= 4) {
        window_size = atoi(argv[3]);
        if (window_size > MAX_WINDOW_SIZE) {
            window_size = MAX_WINDOW_SIZE;
        }
    }
    
    // 打开输出文件
    output_file = fopen(output_filename, "wb");
    if (!output_file) {
        perror("Failed to open output file");
        exit(1);
    }
    
    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
        fprintf(stderr, "WSAStartup failed: %d\n", WSAGetLastError());
        cleanup(1);
    }
    wsa_initialized = true;
    
    // 创建UDP套接字
    sockfd = socket(AF_INET, SOCK_DGRAM, 0);
    if (sockfd == INVALID_SOCKET_VALUE) {
        fprintf(stderr, "socket creation failed: %d\n", WSAGetLastError());
        cleanup(1);
    }
    
    // 设置服务器地址
    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sin_family = AF_INET;
    server_addr.sin_addr.s_addr = INADDR_ANY;
    server_addr.sin_port = htons(port);
    
    // 绑定套接字
    int bind_result = bind(sockfd, (struct sockaddr*)&server_addr, sizeof(server_addr));
    if (bind_result == SOCKET_ERROR) {
        fprintf(stderr, "bind failed: %d\n", WSAGetLastError());
        cleanup(1);
    }
    
    printf("Receiver listening on port %d, window size: %u\n", port, window_size);
    printf("Output file: %s\n", output_filename);
    
    conn_state = LISTEN;
    init_recv_window();
    
    // 注册信号处理
    signal(SIGINT, cleanup);
    signal(SIGTERM, cleanup);
    
    // 开始接收循环
    receive_loop();
    
    cleanup(0);
    return 0;
}

