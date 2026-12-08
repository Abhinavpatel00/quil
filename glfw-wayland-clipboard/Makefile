# Makefile for GLFW Wayland Clipboard Standalone Test

CC ?= gcc
CFLAGS ?= -std=c99 -Wall -Wextra -O2 -I../third_party/glfw/include
LDFLAGS ?= ../build/glfw-wayland/src/libglfw3.a -lwayland-client -lwayland-cursor -lwayland-egl -lxkbcommon -lm -lpthread

TARGET = test_clipboard

all: $(TARGET)

$(TARGET): test_clipboard.c
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS)

test: $(TARGET)
	./$(TARGET)

clean:
	rm -f $(TARGET)

.PHONY: all test clean
