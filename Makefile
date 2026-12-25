CC := gcc
CPPFLAGS := -Iinclude
CFLAGS ?= -std=c2x -Wall -Wextra -Wpedantic -O2 -g
LDLIBS := -lcrypto -pthread

.PHONY: all clean

all: tracker peer downloader

tracker: src/tracker/tracker.c include/common.h include/protocol.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $< -o $@ $(LDLIBS)

peer: src/peer/peer.c include/common.h include/protocol.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $< -o $@ $(LDLIBS)

downloader: src/peer/downloader.c include/common.h include/protocol.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $< -o $@ $(LDLIBS)

clean:
	rm -f tracker peer downloader
