# Makefile for the FIFO client-server project (Linux, GCC or Clang)

CC      ?= gcc
CFLAGS  ?= -std=c11 -Wall -Wextra -Wpedantic -Wshadow -Wconversion -O2
CPPFLAGS += -Iinclude
LDLIBS_SERVER = -lm

BUILD := build
BINS  := $(BUILD)/server $(BUILD)/client

.PHONY: all debug test check clean help

all: $(BINS)

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/server: src/server.c include/protocol.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ src/server.c $(LDLIBS_SERVER)

$(BUILD)/client: src/client.c include/protocol.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ src/client.c

$(BUILD)/send_raw: tests/send_raw.c include/protocol.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ tests/send_raw.c

# Rebuild with AddressSanitizer + UndefinedBehaviorSanitizer for bug hunting.
debug: clean
	$(MAKE) CFLAGS="-std=c11 -Wall -Wextra -Wpedantic -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer"

# Run the automated integration tests (builds everything first).
test: all $(BUILD)/send_raw
	@bash tests/run_tests.sh

check: test

clean:
	rm -rf $(BUILD)

help:
	@echo "make         build build/server and build/client"
	@echo "make test    run the integration test suite"
	@echo "make debug   rebuild with sanitizers (then run: make test)"
	@echo "make clean   remove build artefacts"
