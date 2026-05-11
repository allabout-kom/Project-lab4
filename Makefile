#B3第二次修改，在merge之前
CC = gcc
CFLAGS = -Wall -Wextra -std=c99 -O2
LDFLAGS = -lm -lws2_32
RM = del /f /q

# 目标文件
TARGETS = sender receiver

# 默认目标
all: $(TARGETS)

# 发送端
sender: sender.c protocol.h
	$(CC) $(CFLAGS) -o sender sender.c $(LDFLAGS)

# 接收端
receiver: receiver.c protocol.h
	$(CC) $(CFLAGS) -o receiver receiver.c $(LDFLAGS)

# 清理
clean:
	$(RM) $(TARGETS) $(addsuffix .exe,$(TARGETS)) *.o

# 测试 (Windows only)
test: all
	@echo "Starting test..."
	@echo "Please run receiver in another terminal: receiver.exe 8888 output.bin"
	@echo "Then run sender: sender.exe 127.0.0.1 8888 input.bin"

.PHONY: all clean test

