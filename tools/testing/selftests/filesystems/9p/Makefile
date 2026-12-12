# SPDX-License-Identifier: GPL-2.0

CFLAGS += -Wall -O2 -g $(KHDR_INCLUDES) -pthread
LDLIBS += -lpthread

TEST_GEN_PROGS := lock_test

include ../../lib.mk

$(OUTPUT)/lock_test: lock_test.c p9_server.c
