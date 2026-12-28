# Makefile for uart_pty_bridge
#
# Target QNX 8.0 (KR260 Cortex-A53 / aarch64le):
#   source ~/qnx800/qnxsdp-env.sh
#   make
#
# Host Linux syntax/smoke test:
#   make linux

QCC      ?= qcc -Vgcc_ntoaarch64le
QCFLAGS  ?= -O2 -Wall -Wextra -Werror
QLDFLAGS ?=

CC       ?= gcc
CFLAGS   ?= -O2 -Wall -Wextra -Werror -pthread
LDFLAGS  ?= -pthread

SRC      := uart_pty_bridge.c pl_spi.h ../../shared/spi_frame.h
TARGET   := uart_pty_bridge
LINUX_TARGET := uart_pty_bridge.linux

.PHONY: all linux clean

all: $(TARGET)

$(TARGET): $(SRC)
	$(QCC) $(QCFLAGS) -o $@ $< $(QLDFLAGS)

linux: $(LINUX_TARGET)

$(LINUX_TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

clean:
	rm -f $(TARGET) $(LINUX_TARGET) *.o
