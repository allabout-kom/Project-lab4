//B3第二次修改，在merge之前
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <signal.h>
#include <math.h>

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
#include <dirent.h>
#include <sys/stat.h>

#define SENDTO(sock, buf, len, flags, to, tolen) \
    sendto((sock), (const char*)(buf), (int)(len), (flags), (const struct sockaddr*)(to), (int)(tolen))
#define RECVFROM(sock, buf, len, flags, from, fromlen) \
    recvfrom((sock), (char*)(buf), (int)(len), (flags), (struct sockaddr*)(from), (int*)(fromlen))

static int portable_inet_pton(int af, const char* src, void* dst) {
    if (af == AF_INET) {
        unsigned long addr = inet_addr(src);
        if (addr == INADDR_NONE) {
            return 0;  // invalid
        }
        ((struct in_addr*)dst)->s_addr = addr;
        return 1;
    }
    return -1;  // not supported
}
#define inet_pton portable_inet_pton

#define BUFFER_SIZE 65536

// 全局变量
SOCKET_TYPE sockfd = INVALID_SOCKET_VALUE;
struct sockaddr_in server_addr;
ConnectionState conn_state = CLOSED;
uint32_t next_seq = 0;
uint32_t send_base = 0;
uint16_t window_size = DEFAULT_WINDOW_SIZE;
SendWindowEntry send_window[MAX_WINDOW_SIZE];
FILE* input_file = NULL;
size_t file_size = 0;
Statistics stats = {0};
bool wsa_initialized = false;

// RENO拥塞控制参数
CongestionState cwnd_state = SLOW_START;
uint32_t cwnd = 1;              // 拥塞窗口（以包为单位）
uint32_t ssthresh = 16;         // 慢启动阈值
uint32_t dup_ack_count = 0;     // 重复ACK计数
uint32_t last_ack = 0;          // 最后一个ACK号
uint64_t rtt = INITIAL_RTT;     // 往返时间
uint64_t rtt_var = INITIAL_RTT / 2;  // RTT方差

// 信号处理
void cleanup(int sig) {
    (void)sig;
    if (input_file) {
        fclose(input_file);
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

// 初始化发送窗口
void init_send_window() {
    for (int i = 0; i < MAX_WINDOW_SIZE; i++) {
        send_window[i].acked = false;
        send_window[i].retransmitted = false;
        send_window[i].seq_num = 0;
        send_window[i].retry_count = 0;
    }
}

// 查找发送窗口中的位置
int find_send_window_slot(uint32_t seq_num) {
    for (int i = 0; i < window_size; i++) {
        if (send_window[i].seq_num == seq_num && !send_window[i].acked) {
            return i;
        }
    }
    return -1;
}

// 获取可用窗口大小（考虑拥塞窗口）
uint32_t get_available_window() {
    uint32_t in_flight_packets = 0;

    // 计算飞行中的包数量（在窗口内的未确认包）
    for (int i = 0; i < window_size; i++) {
        if (!send_window[i].acked && send_window[i].send_time > 0 &&
            send_window[i].seq_num >= send_base) {
            in_flight_packets++;
        }
    }

    // 拥塞窗口和接收窗口的较小值
    uint32_t effective_window = (cwnd < window_size) ? cwnd : window_size;

    if (effective_window > in_flight_packets) {
        return effective_window - in_flight_packets;
    }
    return 0;
}

// 发送数据包
int send_packet(uint32_t seq_num, const uint8_t* data, uint16_t data_len) {
    Packet packet;
    build_packet(&packet, PKT_DATA, seq_num, 0, window_size, data, data_len);
    
    ssize_t sent = SENDTO(sockfd, &packet, sizeof(PacketHeader) + data_len, 0,
                          (struct sockaddr*)&server_addr, sizeof(server_addr));
    
    if (sent >= 0) {
        // 使用包序号映射到窗口槽位（循环使用）
        // 将序列号转换为包编号，然后取模映射到窗口数组
        uint32_t packet_num = seq_num / MAX_PAYLOAD_SIZE;
        int slot = packet_num % window_size;
        
        if (slot >= 0) {
            memcpy(&send_window[slot].packet, &packet, sizeof(Packet));
            send_window[slot].seq_num = seq_num;
            send_window[slot].acked = false;
            send_window[slot].send_time = get_current_time_ms();
            send_window[slot].retry_count = 0;
        }
        
        stats.total_bytes_sent += data_len;
        stats.total_packets_sent++;
        print_packet_info(&packet, "SEND");
        return 0;
    } else {
        perror("sendto failed");
        return -1;
    }
}

// 重传数据包
void retransmit_packet(int slot) {
    if (slot < 0 || slot >= window_size) return;
    
    SendWindowEntry* entry = &send_window[slot];
    if (entry->acked) return;
    
    Packet* packet = &entry->packet;
    uint16_t data_len = packet->header.length;
    
    ssize_t sent = SENDTO(sockfd, packet, sizeof(PacketHeader) + data_len, 0,
                          (struct sockaddr*)&server_addr, sizeof(server_addr));
    
    if (sent >= 0) {
        entry->retransmitted = true;
        entry->send_time = get_current_time_ms();
        entry->retry_count++;
        stats.retransmissions++;
        stats.total_packets_sent++;
        print_packet_info(packet, "RETRANSMIT");
        
        // RENO: 快速重传后进入快速恢复
        if (entry->retry_count >= 3) {
            ssthresh = cwnd / 2;
            if (ssthresh < 2) ssthresh = 2; // 最小值从1提升到2，保证慢启动空间
            cwnd = ssthresh + 3;  // +3是因为已经收到了3个重复ack
            cwnd_state = FAST_RECOVERY;
            printf("Fast retransmit triggered, cwnd=%u, ssthresh=%u\n",
                   cwnd, ssthresh);
        }
    }
}

// 处理ACK包
void handle_ack(const Packet* ack_packet) {
    uint32_t ack_num = ack_packet->header.ack_num;
    uint16_t recv_window = ack_packet->header.window_size;
    
    printf("Received ACK %u, window: %u\n", ack_num, recv_window);
    
    // 处理SACK（如果存在）
    if (ack_packet->header.flags & FLAG_SACK) {
        ExtendedACK* sack_ack = (ExtendedACK*)ack_packet;
        printf("SACK blocks: %u\n", sack_ack->sack_count);

        // 处理SACK块：标记被选择确认的包
        for (uint8_t i = 0; i < sack_ack->sack_count; i++) {
            uint32_t sack_start = sack_ack->sacks[i].start_seq;
            uint32_t sack_end = sack_ack->sacks[i].end_seq;

            printf("  Processing SACK block: [%u, %u)\n", sack_start, sack_end);

            // 找到并标记该范围内的包为已确认
            for (int j = 0; j < window_size; j++) {
                if (!send_window[j].acked &&
                    send_window[j].seq_num >= sack_start &&
                    send_window[j].seq_num < sack_end) {

                    uint32_t packet_num = send_window[j].seq_num / MAX_PAYLOAD_SIZE;
                    int slot = packet_num % window_size;

                    if (slot >= 0 && slot < window_size) {
                        send_window[slot].acked = true;
                        printf("    SACK confirmed packet seq %u\n", send_window[j].seq_num);
                    }
                }
            }
        }
    }

    // 更新发送窗口
    bool new_ack = false;
    if (ack_num > send_base) {
        // 新的确认，更新send_base
        send_base = ack_num;
        new_ack = true;

        // 标记已确认的包（基于累积确认）
        // 累积确认意味着所有小于ack_num的包都被确认了
        for (int i = 0; i < window_size; i++) {
            if (send_window[i].seq_num < ack_num && !send_window[i].acked) {
                send_window[i].acked = true;

                // 更新RTT估计（Karn算法：只对未重传的包更新RTT）
                if (send_window[i].send_time > 0 && !send_window[i].retransmitted) {
                    uint64_t sample_rtt = get_current_time_ms() -
                                         send_window[i].send_time;
                    int64_t diff = (int64_t)sample_rtt - (int64_t)rtt;
                    rtt_var = (3 * rtt_var + (diff < 0 ? -diff : diff)) / 4;
                    rtt = (7 * rtt + sample_rtt) / 8;
                }
            }
        }

        // RENO拥塞控制
        if (new_ack) {
            dup_ack_count = 0;

            if (cwnd_state == SLOW_START) {
                cwnd++;
                if (cwnd >= ssthresh) {
                    cwnd_state = CONGESTION_AVOIDANCE;
                    printf("Entering congestion avoidance, cwnd=%u\n", cwnd);
                }
            } else if (cwnd_state == CONGESTION_AVOIDANCE) {
                // 线性增长：每收到cwnd个ACK，cwnd加1
                static uint32_t ack_count = 0;
                ack_count++;
                if (ack_count >= cwnd) {
                    cwnd++;
                    ack_count = 0;
                    printf("Congestion avoidance: cwnd increased to %u\n", cwnd);
                }
            } else if (cwnd_state == FAST_RECOVERY) {
                cwnd = ssthresh;
                if (cwnd < 2) cwnd = 2; // 确保退出快速恢复时至少能发送2个包
                cwnd_state = CONGESTION_AVOIDANCE;
                printf("Exiting fast recovery, cwnd=%u\n", cwnd);
            }
        }
    } else if (ack_num == last_ack) {
        // 重复ACK
        dup_ack_count++;
        printf("Duplicate ACK %u (count: %u)\n", ack_num, dup_ack_count);
        
        // RENO: 3个重复ACK触发快速重传
        if (dup_ack_count == 3) {
            // 找到最早未确认的包并重传
            for (int i = 0; i < window_size; i++) {
                if (!send_window[i].acked && 
                    send_window[i].seq_num >= send_base) {
                    retransmit_packet(i);
                    break;
                }
            }
            
            ssthresh = cwnd / 2;
            if (ssthresh < 1) ssthresh = 1;
            cwnd = ssthresh + 3;
            cwnd_state = FAST_RECOVERY;
            printf("Fast retransmit (3 dup ACKs), cwnd=%u, ssthresh=%u\n",
                   cwnd, ssthresh);
        } else if (dup_ack_count > 3 && cwnd_state == FAST_RECOVERY) {
            // 快速恢复期间，每个重复ACK增加cwnd
            cwnd++;
        }
    }
    
    last_ack = ack_num;
}

// 检查超时并重传
void check_timeout() {
    if (conn_state != ESTABLISHED) {
        return;  // 只在ESTABLISHED状态检查超时
    }

    uint64_t current_time = get_current_time_ms();
    // 增加20ms常数偏差，防止本地CPU调度抖动导致的误判
    uint64_t timeout = rtt + 4 * rtt_var + 20;  // RTO = RTT + 4*RTTVAR + 20ms
    // 设置最小超时时间为100ms（更灵敏，适合本地网络）
    if (timeout < 100) {
        timeout = 100;
    }
    // 设置最大超时时间为10秒，避免过长等待
    if (timeout > 10000) {
        timeout = 10000;
    }

    // 找到最早的未确认包
    int earliest_unacked = -1;
    uint64_t earliest_time = UINT64_MAX;

    for (int i = 0; i < window_size; i++) {
        if (!send_window[i].acked && send_window[i].seq_num >= send_base &&
            send_window[i].send_time > 0) {  // 确保已发送
            if (send_window[i].send_time < earliest_time) {
                earliest_time = send_window[i].send_time;
                earliest_unacked = i;
            }
        }
    }

    if (earliest_unacked >= 0) {
        uint64_t elapsed = current_time - send_window[earliest_unacked].send_time;

        if (elapsed > timeout) {
            printf("Timeout for seq %u, retransmitting\n",
                   send_window[earliest_unacked].seq_num);

                // RENO: 超时后进入慢启动
                ssthresh = cwnd / 2;
                if (ssthresh < 2) ssthresh = 2; // 保证超时后的ssthresh至少为2
                cwnd = 1;
                cwnd_state = SLOW_START;
                dup_ack_count = 0;

            printf("Timeout, entering slow start, cwnd=%u, ssthresh=%u\n",
                   cwnd, ssthresh);

            retransmit_packet(earliest_unacked);
        }
    }
}

// 发送文件数据
void send_file_data() {
    uint8_t buffer[MAX_PAYLOAD_SIZE];
    
    while (1) {
        // 检查超时
        check_timeout();
        
        // 获取可用窗口
        uint32_t available = get_available_window();
        
        if (available == 0) {
            // 窗口已满，等待ACK
            sleep_ms(10);
            continue;
        }
        
        // 读取并发送数据
        size_t bytes_read = fread(buffer, 1, MAX_PAYLOAD_SIZE, input_file);
        
        if (bytes_read == 0) {
            // 文件读取完成，检查是否所有数据都已确认
            bool all_acked = true;
            for (int i = 0; i < window_size; i++) {
                if (!send_window[i].acked && 
                    send_window[i].seq_num >= send_base) {
                    all_acked = false;
                    break;
                }
            }
            
            if (all_acked) {
                break;  // 所有数据已发送并确认
            }
            
            // 继续等待ACK
            sleep_ms(10);
            continue;
        }
        
        // 发送数据包
        if (send_packet(next_seq, buffer, bytes_read) == 0) {
            next_seq += bytes_read;
            if (next_seq > MAX_SEQ_NUM) {
                next_seq = 0;
            }
        } else {
            break;
        }
    }
}

// 建立连接（三次握手）
int establish_connection() {
    Packet syn_packet;
    build_packet(&syn_packet, PKT_SYN, 0, 0, window_size, NULL, 0);

    printf("Sending SYN...\n");

    ssize_t sent = SENDTO(sockfd, &syn_packet, sizeof(PacketHeader), 0,
                          (struct sockaddr*)&server_addr, sizeof(server_addr));

    if (sent < 0) {
        perror("sendto SYN failed");
        return -1;
    }

    // 等待SYN-ACK
    fd_set readfds;
    struct timeval timeout;
    Packet recv_packet;

    for (int retry = 0; retry < MAX_RETRIES; retry++) {
        FD_ZERO(&readfds);
        FD_SET(sockfd, &readfds);
        timeout.tv_sec = 2;
        timeout.tv_usec = 0;

        int result = select((int)(sockfd + 1), &readfds, NULL, NULL, &timeout);

        if (result > 0 && FD_ISSET(sockfd, &readfds)) {
            ssize_t recv_len = RECVFROM(sockfd, &recv_packet, sizeof(Packet), 0,
                                        NULL, NULL);

            if (recv_len > 0 && verify_checksum(&recv_packet)) {
                if (recv_packet.header.type == PKT_SYN_ACK) {
                    printf("Received SYN-ACK, sending ACK...\n");

                    // 发送第三次握手的ACK
                    Packet ack_packet;
                    build_packet(&ack_packet, PKT_ACK, 0, recv_packet.header.seq_num + 1,
                                window_size, NULL, 0);

                    SENDTO(sockfd, &ack_packet, sizeof(PacketHeader), 0,
                           (struct sockaddr*)&server_addr, sizeof(server_addr));

                    printf("Three-way handshake completed, connection established\n");
                    conn_state = ESTABLISHED;
                    next_seq = 0;
                    send_base = 0;
                    init_send_window();
                    stats.start_time = get_current_time_ms();
                    return 0;
                }
            }
        }

        // 超时重传SYN
        printf("SYN timeout, retrying...\n");
        SENDTO(sockfd, &syn_packet, sizeof(PacketHeader), 0,
               (struct sockaddr*)&server_addr, sizeof(server_addr));
    }

    printf("Failed to establish connection\n");
    return -1;
}

// 关闭连接（四次挥手）
void close_connection() {
    // 第一步：发送FIN
    Packet fin_packet;
    build_packet(&fin_packet, PKT_FIN, next_seq, 0, window_size, NULL, 0);

    printf("Sending FIN...\n");
    SENDTO(sockfd, &fin_packet, sizeof(PacketHeader), 0,
           (struct sockaddr*)&server_addr, sizeof(server_addr));

    conn_state = FIN_WAIT_1;  // 进入FIN_WAIT_1状态

    // 等待FIN-ACK或对方的FIN
    fd_set readfds;
    struct timeval timeout;
    Packet recv_packet;

    timeout.tv_sec = 2;
    timeout.tv_usec = 0;

    for (int retry = 0; retry < MAX_RETRIES; retry++) {
        FD_ZERO(&readfds);
        FD_SET(sockfd, &readfds);

        int result = select((int)(sockfd + 1), &readfds, NULL, NULL, &timeout);

        if (result > 0 && FD_ISSET(sockfd, &readfds)) {
            ssize_t recv_len = RECVFROM(sockfd, &recv_packet, sizeof(Packet), 0,
                                        NULL, NULL);

            if (recv_len > 0 && verify_checksum(&recv_packet)) {
                if (recv_packet.header.type == PKT_FIN_ACK) {
                    printf("Received FIN-ACK, waiting for peer FIN...\n");
                    conn_state = FIN_WAIT_2;  // 进入FIN_WAIT_2状态

                    // 继续等待对方的FIN
                    FD_ZERO(&readfds);
                    FD_SET(sockfd, &readfds);
                    timeout.tv_sec = 2;
                    timeout.tv_usec = 0;

                    result = select((int)(sockfd + 1), &readfds, NULL, NULL, &timeout);

                    if (result > 0 && FD_ISSET(sockfd, &readfds)) {
                        recv_len = RECVFROM(sockfd, &recv_packet, sizeof(Packet), 0,
                                           NULL, NULL);

                        if (recv_len > 0 && verify_checksum(&recv_packet)) {
                            if (recv_packet.header.type == PKT_FIN) {
                                printf("Received peer FIN, sending final ACK...\n");

                                // 发送最后的ACK
                                Packet ack_packet;
                                build_packet(&ack_packet, PKT_FIN_ACK, 0,
                                           recv_packet.header.seq_num + 1, window_size, NULL, 0);

                                SENDTO(sockfd, &ack_packet, sizeof(PacketHeader), 0,
                                       (struct sockaddr*)&server_addr, sizeof(server_addr));

                                printf("Four-way handshake completed, connection closed\n");
                                conn_state = CLOSED;
                                stats.end_time = get_current_time_ms();
                                return;
                            }
                        }
                    }
                } else if (recv_packet.header.type == PKT_FIN) {
                    // 同时关闭的情况：收到FIN但还没收到FIN-ACK
                    printf("Received peer FIN, sending FIN-ACK and final ACK...\n");

                    // 发送FIN-ACK
                    Packet fin_ack;
                    build_packet(&fin_ack, PKT_FIN_ACK, 0, recv_packet.header.seq_num + 1,
                                window_size, NULL, 0);
                    SENDTO(sockfd, &fin_ack, sizeof(PacketHeader), 0,
                           (struct sockaddr*)&server_addr, sizeof(server_addr));

                    // 发送最后的ACK
                    Packet ack_packet;
                    build_packet(&ack_packet, PKT_ACK, 0, recv_packet.header.seq_num + 1,
                                window_size, NULL, 0);
                    SENDTO(sockfd, &ack_packet, sizeof(PacketHeader), 0,
                           (struct sockaddr*)&server_addr, sizeof(server_addr));

                    printf("Four-way handshake completed, connection closed\n");
                    conn_state = CLOSED;
                    stats.end_time = get_current_time_ms();
                    return;
                }
            }
        }

        // 重传FIN
        printf("FIN timeout, retrying...\n");
        SENDTO(sockfd, &fin_packet, sizeof(PacketHeader), 0,
               (struct sockaddr*)&server_addr, sizeof(server_addr));
    }

    printf("Connection close timeout, forcing close\n");
    conn_state = CLOSED;
    stats.end_time = get_current_time_ms();
}

// 接收ACK线程（简化版：在主循环中处理）
void receive_ack_loop() {
    fd_set readfds;
    struct timeval timeout;
    Packet recv_packet;
    
    while (conn_state == ESTABLISHED) {
        FD_ZERO(&readfds);
        FD_SET(sockfd, &readfds);
        timeout.tv_sec = 0;
        timeout.tv_usec = 100000;  // 100ms
        
        int result = select((int)(sockfd + 1), &readfds, NULL, NULL, &timeout);
        
        if (result > 0 && FD_ISSET(sockfd, &readfds)) {
            ssize_t recv_len = RECVFROM(sockfd, &recv_packet, sizeof(Packet), 0,
                                        NULL, NULL);
            
            if (recv_len > 0 && verify_checksum(&recv_packet)) {
                if (recv_packet.header.type == PKT_ACK) {
                    handle_ack(&recv_packet);
                }
            }
        }
        
        check_timeout();
    }
}
// 判断路径是否为目录
static bool is_directory_path(const char* path) {
    struct stat st;
    if (stat(path, &st) != 0) return false;
    return S_ISDIR(st.st_mode);
}

// 在已经打开的 input_file 上执行传输循环（假设 conn_state 已经为 ESTABLISHED）
static int transfer_open_file_and_wait_for_completion() {
    init_send_window();

    fd_set readfds;
    struct timeval select_timeout;
    uint8_t buffer[MAX_PAYLOAD_SIZE];
    bool file_done = false;

    while (conn_state == ESTABLISHED) {
        // 检查超时
        check_timeout();

        // 设置select
        FD_ZERO(&readfds);
        FD_SET(sockfd, &readfds);
        select_timeout.tv_sec = 0;
        select_timeout.tv_usec = 10000;  // 10ms

        int result = select((int)(sockfd + 1), &readfds, NULL, NULL, &select_timeout);

        // 处理接收的ACK
        if (result > 0 && FD_ISSET(sockfd, &readfds)) {
            Packet recv_packet;
            ssize_t recv_len = RECVFROM(sockfd, &recv_packet, sizeof(Packet), 0,
                                        NULL, NULL);

            if (recv_len > 0 && verify_checksum(&recv_packet)) {
                if (recv_packet.header.type == PKT_ACK) {
                    handle_ack(&recv_packet);
                }
            }
        }

        // 发送数据（如果窗口允许）
        if (!file_done) {
            uint32_t available_bytes = get_available_window();

            if (available_bytes > 0) {  // 只要还有包槽位就发送
                size_t bytes_read = fread(buffer, 1, MAX_PAYLOAD_SIZE, input_file);

                if (bytes_read > 0) {
                    send_packet(next_seq, buffer, bytes_read);
                    next_seq += bytes_read;
                } else {
                    file_done = true;
                }
            }
        } else {
            // 文件发送完成，检查是否所有数据都已确认
            bool all_acked = true;
            for (int i = 0; i < window_size; i++) {
                if (!send_window[i].acked &&
                    send_window[i].seq_num >= send_base &&
                    send_window[i].seq_num < next_seq) {
                    all_acked = false;
                    break;
                }
            }
            
            if (all_acked) {
                // 等待一小段时间确保所有ACK都被处理
                sleep_ms(100);
                break;
            }
        }
    }

    // 再次确认所有包都被确认
    bool final_check = true;
    for (int i = 0; i < window_size; i++) {
        if (!send_window[i].acked && send_window[i].send_time > 0 &&
            send_window[i].seq_num >= send_base) {
            final_check = false;
            break;
        }
    }

    if (final_check) {
        // 关闭连接
        close_connection();
    } else {
        printf("Warning: Some packets may not be fully acknowledged\n");
        close_connection();
    }

    stats.end_time = get_current_time_ms();

    // 打印统计信息（本次传输）
    uint64_t duration = stats.end_time - stats.start_time;
    double throughput = 0;
    if (duration > 0) {
        throughput = (double)stats.total_bytes_sent * 8.0 / duration; // Kbps
    }

    printf("\n=== Transfer Statistics ===\n");
    printf("Total bytes sent: %llu\n", (unsigned long long)stats.total_bytes_sent);
    printf("Total packets sent: %llu\n", (unsigned long long)stats.total_packets_sent);
    printf("Retransmissions: %llu\n", (unsigned long long)stats.retransmissions);
    printf("Transfer time: %llu ms\n", (unsigned long long)duration);
    printf("Average throughput: %.2f Kbps\n", throughput);
    printf("==========================\n");

    return 0;
}

int main(int argc, char* argv[]) {
    if (argc < 4) {
        printf("Usage: %s <server_ip> <server_port> <input_file> [window_size] [initial_rtt_ms]\n",
               argv[0]);
        exit(1);
    }
    
    const char* server_ip = argv[1];
    int server_port = atoi(argv[2]);
    const char* input_filename = argv[3];
    
    if (argc >= 5) {
        window_size = atoi(argv[4]);
        if (window_size > MAX_WINDOW_SIZE) {
            window_size = MAX_WINDOW_SIZE;
        }
    }
    // 可选：手动设置初始 RTT（毫秒），用于调整 RTO 初始值
    if (argc >= 6) {
        uint64_t user_initial_rtt = (uint64_t)atoi(argv[5]);
        if (user_initial_rtt > 0) {
            // 设置更保守的初始RTT，避免用户设置过小的值导致过早超时
            rtt = (user_initial_rtt < 100) ? 100 : user_initial_rtt;
            rtt_var = rtt / 2;
            printf("Using conservative initial RTT: %llu ms (user specified: %llu ms)\n",
                   (unsigned long long)rtt, (unsigned long long)user_initial_rtt);
        }
    }
    
    // 初始化 Winsock（Windows）并创建 UDP 套接字
#ifdef _WIN32
    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
        fprintf(stderr, "WSAStartup failed: %d\n", WSAGetLastError());
        cleanup(1);
    }
    wsa_initialized = true;
#endif

    // 创建UDP套接字
    sockfd = socket(AF_INET, SOCK_DGRAM, 0);
    if (sockfd == INVALID_SOCKET_VALUE) {
        fprintf(stderr, "socket creation failed: %d\n", WSAGetLastError());
        cleanup(1);
    }

    // 设置服务器地址
    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sin_family = AF_INET;
    server_addr.sin_port = htons(server_port);
    if (inet_pton(AF_INET, server_ip, &server_addr.sin_addr) <= 0) {
        perror("Invalid address");
        cleanup(1);
    }

    printf("Connecting to %s:%d, window size: %u\n",
           server_ip, server_port, window_size);
    
    // 注册信号处理
    signal(SIGINT, cleanup);
    signal(SIGTERM, cleanup);

    // 判断输入是文件还是目录
    if (is_directory_path(input_filename)) {
        DIR* dir = opendir(input_filename);
        if (!dir) {
            perror("Failed to open input directory");
            cleanup(1);
        }

        struct dirent* entry;
        char filepath[4096];

        while ((entry = readdir(dir)) != NULL) {
            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;

            // 拼接路径（跨平台兼容，支持用户输入的各种分隔符）
            char normalized_path[4096];
            strcpy(normalized_path, input_filename);

            // 规范化路径：移除末尾的分隔符
            size_t len = strlen(normalized_path);
            if (len > 0 && (normalized_path[len-1] == '/' || normalized_path[len-1] == '\\')) {
                normalized_path[len-1] = '\0';
            }

            snprintf(filepath, sizeof(filepath), "%s\\%s", normalized_path, entry->d_name);

            // 跳过子目录
            struct stat st;
            if (stat(filepath, &st) != 0) continue;
            if (S_ISDIR(st.st_mode)) continue;

            input_file = fopen(filepath, "rb");
            if (!input_file) {
                fprintf(stderr, "Failed to open %s, skipping\n", filepath);
                continue;
            }

            // 获取文件大小
            fseek(input_file, 0, SEEK_END);
            file_size = ftell(input_file);
            fseek(input_file, 0, SEEK_SET);
            printf("File: %s, size: %zu bytes\n", filepath, file_size);

            // 建立连接并传输
            if (establish_connection() < 0) {
                fclose(input_file);
                continue;
            }

            transfer_open_file_and_wait_for_completion();

            fclose(input_file);
            input_file = NULL;
        }

        closedir(dir);
    } else {
        // 单文件传输
        input_file = fopen(input_filename, "rb");
        if (!input_file) {
            perror("Failed to open input file");
            cleanup(1);
        }

        // 获取文件大小
        fseek(input_file, 0, SEEK_END);
        file_size = ftell(input_file);
        fseek(input_file, 0, SEEK_SET);
        printf("File size: %zu bytes\n", file_size);

        // 建立连接并传输
        if (establish_connection() < 0) {
            cleanup(1);
        }

        transfer_open_file_and_wait_for_completion();

        if (input_file) {
            fclose(input_file);
            input_file = NULL;
        }
    }

    cleanup(0);
    return 0;
}

