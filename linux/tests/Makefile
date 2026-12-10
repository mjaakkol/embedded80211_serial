# SPDX-License-Identifier: GPL-2.0
# Userspace test harness for the pure embedded80211 logic (framing, CRC,
# stream assembler, protobuf codec). Builds with host gcc — no kernel — and
# runs on the Pi or the dev machine. CONFIG_KUNIT is not set on the target
# kernel, so pure logic is verified here and kernel integration via the
# module self-tests + mock transport.
CC ?= gcc
CFLAGS ?= -Wall -Wextra -O2 -g -std=gnu11 -I..

TESTS := test_link test_stream test_pb test_proto test_h4

all: $(TESTS)

test_link: test_link.c ../e80211_crc.c
	$(CC) $(CFLAGS) -o $@ test_link.c ../e80211_crc.c

test_stream: test_stream.c ../e80211_stream.c ../e80211_crc.c
	$(CC) $(CFLAGS) -o $@ test_stream.c ../e80211_stream.c ../e80211_crc.c

test_pb: test_pb.c ../e80211_pb.c
	$(CC) $(CFLAGS) -o $@ test_pb.c ../e80211_pb.c

test_proto: test_proto.c ../e80211_proto.c ../e80211_pb.c
	$(CC) $(CFLAGS) -o $@ test_proto.c ../e80211_proto.c ../e80211_pb.c

test_h4: test_h4.c ../e80211_h4_asm.c
	$(CC) $(CFLAGS) -o $@ test_h4.c ../e80211_h4_asm.c

run: all
	@rc=0; for t in $(TESTS); do echo "== $$t =="; ./$$t || rc=1; done; exit $$rc

clean:
	rm -f $(TESTS)

.PHONY: all run clean