# 这是基于B2分支的修改。我们修改一下readme.md文件。
# 可靠数据传输协议实现

基于 UDP 的可靠数据传输协议，实现了连接管理、差错检测、选择确认、流量控制和 RENO 拥塞控制。

## 功能特性

- ✓ 连接管理：三次握手建立连接，四次挥手关闭连接
- ✓ 差错检测：16位校验和
- ✓ 确认重传：选择确认（Selective Repeat）+ 流水线传输
- ✓ 流量控制：固定大小滑动窗口
- ✓ 拥塞控制：RENO 算法（慢启动、拥塞避免、快速恢复）
- ✓ RTT 估计：动态超时计算
- ✓ 非阻塞 I/O：使用 select 实现

## 编译

```bash
mingw32-make 
```

## 使用方法
防止占用：
tasklist /fi "imagename eq receiver.exe"
taskkill /im receiver.exe /f && taskkill /im sender.exe /f
**终端 1（接收端）：**

receiver.exe 10001 output_single3.bin 16

**终端 2（发送端）：**

sender.exe 127.0.0.1 10001 testcase\1.jpg 16 50

模拟测试用：sender.exe 127.0.0.1 8000 testcase\1.jpg 16 50



**验证结果：**
```bash
fc /b testcase\helloworld.txt output_single3.bin >nul && echo ✓ 文件传输成功！ || echo ✗ 文件不匹配
```

## 测试

### 创建测试文件

```bash
dd if=/dev/urandom of=input.bin bs=1024 count=100  # 100KB 测试文件
```

### 测试不同窗口大小

```bash
./run_test.sh 8     # 小窗口
./run_test.sh 16    # 中等窗口
./run_test.sh 32    # 大窗口
./run_test.sh 64    # 最大窗口
```

### 测试丢包情况

使用 `tc` 工具模拟网络丢包：

```bash
# 添加 10% 丢包率
sudo tc qdisc add dev lo root netem loss 10%

# 运行测试
./run_test.sh 16

# 删除丢包设置
sudo tc qdisc del dev lo root
```

## 协议设计

详细的协议设计说明请参阅：
- [PROTOCOL_DESIGN.md](PROTOCOL_DESIGN.md) - 协议格式和机制
- [IMPLEMENTATION.md](IMPLEMENTATION.md) - 实现细节

## 文件结构

```
├── protocol.h          # 协议定义（数据包格式、常量）
├── utils.c             # 工具函数（校验和、时间、窗口管理）
├── sender.c            # 发送端实现
├── receiver.c          # 接收端实现
├── Makefile            # 编译配置
├── run_test.sh         # 测试脚本
├── README.md           # 本文件
├── PROTOCOL_DESIGN.md  # 协议设计文档
└── IMPLEMENTATION.md   # 实现说明文档
```

## 性能指标

在本地测试环境（127.0.0.1）下：
- 文件大小：100KB
- 窗口大小：16
- 传输时间：< 1秒
- 吞吐率：> 100 KB/s

## 注意事项

1. 确保端口未被占用
2. 接收端需要先启动
3. 窗口大小范围：1-64
4. 最大载荷大小：1024 字节
5. 序列号范围：0-65535（会回绕）

## 故障排除

### 端口被占用

```bash
# 查找占用端口的进程
lsof -i :9999

# 或使用 pkill 清理
pkill -9 receiver sender
```

### 文件传输失败

1. 检查接收端日志：`cat receiver.log`
2. 确认网络连接正常
3. 尝试增大窗口大小
4. 检查磁盘空间

## 作者

计算机网络实验 - Lab2

## 许可

MIT License
