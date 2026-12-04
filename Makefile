# Copyright (c) 2026 Xu Kaisheng
# SPDX-License-Identifier: Apache-2.0

# 主机端仿真测试：make test
CC      ?= cc
CFLAGS  ?= -std=c99 -O1 -g -Wall -Wextra -Wpedantic -Wshadow -Wconversion
INCLUDE := -Iinclude -Isrc -Itests

test: build/test_tsync
	./build/test_tsync

build/test_tsync: tests/test_tsync.c tests/unit_master.c tests/unit_slave.c tests/rename.h \
                  src/tsync.c src/tsync_model.c src/tsync_model.h include/tsync.h
	mkdir -p build
	$(CC) $(CFLAGS) $(INCLUDE) tests/test_tsync.c tests/unit_master.c tests/unit_slave.c \
	      src/tsync_model.c -lm -o $@

.PHONY: test
