# ============================================================================
# KVStore 构建
#
#   make                 release 版 kvstore（默认）
#   make -j              并行构建
#   make debug           带 -g 的 debug 版
#   make slave           release 对象的 slave 版
#   make nojemalloc      不用 jemalloc 的 noje 版
#   make compile         只编译 release 目标文件（不链接）
#   make compile_debug / compile_nojemalloc
#   make ebpf            只编译 eBPF 程序 + forwarder
#   make test / bench    测试客户端 / 压测工具
#   make list-unit 等    各单元测试
#   make clean
#
# 三种配置使用独立的对象目录，切换配置不会互相污染：
#   build/release/  build/debug/  build/nojemalloc/
# 对象文件带 -MMD 依赖，头文件改动会自动触发重编。
# ============================================================================

CC    := gcc
CLANG := clang

SRC_DIR   := src
SUBDIRS   := core engine network persist replication
BUILD_DIR := build
BPF_DIR   := $(BUILD_DIR)/ebpf
UNIT_DIR  := $(BUILD_DIR)/test

TARGET       := kvstore
DEBUG_TARGET := debug
SLAVE_TARGET := slave
NOJE_TARGET  := noje

# 服务端源文件 = src/*.c 去掉独立程序（forwarder main）和 BPF 程序
SERVER_SRCS := $(filter-out $(SRC_DIR)/replication/XDP.bpf.c $(SRC_DIR)/replication/ebpf_forwarder_main.c, \
                            $(wildcard $(SRC_DIR)/*/*.c))
MAIN_SRC    := main.c

# 各配置的对象目录
REL_DIR  := $(BUILD_DIR)/release
DBG_DIR  := $(BUILD_DIR)/debug
NOJE_DIR := $(BUILD_DIR)/nojemalloc

# 各配置的目标文件（含 main.o）
OBJS_IN = $(patsubst $(SRC_DIR)/%.c,$(1)/%.o,$(SERVER_SRCS)) $(1)/main.o
REL_OBJS  := $(call OBJS_IN,$(REL_DIR))
DBG_OBJS  := $(call OBJS_IN,$(DBG_DIR))
NOJE_OBJS := $(call OBJS_IN,$(NOJE_DIR))

REL_DEPS  := $(REL_OBJS:.o=.d)
DBG_DEPS  := $(DBG_OBJS:.o=.d)
NOJE_DEPS := $(NOJE_OBJS:.o=.d)

# 编译选项
EXTRA_CFLAGS ?=
INCLUDES     := $(addprefix -I$(SRC_DIR)/,$(SUBDIRS))
DEPFLAGS     := -MMD -MP
REL_CFLAGS   := -O2 -DUSE_JEMALLOC $(EXTRA_CFLAGS)
DBG_CFLAGS   := -O2 -g -DUSE_JEMALLOC $(EXTRA_CFLAGS)
NOJE_CFLAGS  := -O2 $(EXTRA_CFLAGS)

# 链接选项
THREAD_LIBS := -lpthread
BASE_LIBS   := -luring -libverbs -lrdmacm $(THREAD_LIBS) -lrocksdb
EBPF_LIBS := -lbpf -lelf -lz
REL_LIBS  := $(BASE_LIBS) $(EBPF_LIBS) -ljemalloc
NOJE_LIBS := $(BASE_LIBS) $(EBPF_LIBS)

BPF_OBJ := $(BPF_DIR)/ebpf_inc_sync.o
BPF_FWD := $(BPF_DIR)/ebpf_forwarder_main
BPF_CFLAGS := -O2 -target bpf -g -I/usr/include/x86_64-linux-gnu

# ============================================================================
# 默认目标
# ============================================================================
all: $(TARGET)

# ============================================================================
# 对象规则：$(call 规则模板,对象目录,配置前缀)
# ============================================================================
define OBJ_RULES
$(1)/%.o: $$(SRC_DIR)/%.c
	@mkdir -p $$(dir $$@)
	$$(CC) $$($(2)_CFLAGS) $$(DEPFLAGS) $$(INCLUDES) -c $$< -o $$@

$(1)/main.o: $$(MAIN_SRC)
	@mkdir -p $$(dir $$@)
	$$(CC) $$($(2)_CFLAGS) $$(DEPFLAGS) $$(INCLUDES) -c $$< -o $$@
endef

$(eval $(call OBJ_RULES,$(REL_DIR),REL))
$(eval $(call OBJ_RULES,$(DBG_DIR),DBG))
$(eval $(call OBJ_RULES,$(NOJE_DIR),NOJE))

-include $(REL_DEPS) $(DBG_DEPS) $(NOJE_DEPS)

# ============================================================================
# 链接
# ============================================================================
$(TARGET): $(REL_OBJS) $(BPF_OBJ) $(BPF_FWD)
	$(CC) $(REL_OBJS) $(REL_LIBS) -o $@

$(DEBUG_TARGET): $(DBG_OBJS) $(BPF_OBJ) $(BPF_FWD)
	$(CC) $(DBG_OBJS) $(REL_LIBS) -o $@

$(SLAVE_TARGET): $(REL_OBJS)
	$(CC) $(REL_OBJS) $(REL_LIBS) -o $@

$(NOJE_TARGET): $(NOJE_OBJS) $(BPF_OBJ) $(BPF_FWD)
	$(CC) $(NOJE_OBJS) $(NOJE_LIBS) -o $@

# 兼容原有目标名：nojemalloc 产出 noje
nojemalloc: $(NOJE_TARGET)

# ============================================================================
# 只编译不链接（兼容原有用法）
# ============================================================================
compile: $(REL_OBJS)
compile_debug: $(DBG_OBJS)
compile_nojemalloc: $(NOJE_OBJS)

# ============================================================================
# eBPF
# ============================================================================
$(BPF_OBJ): $(SRC_DIR)/replication/XDP.bpf.c
	@mkdir -p $(BPF_DIR)
	$(CLANG) $(BPF_CFLAGS) -c $< -o $@

$(BPF_FWD): $(SRC_DIR)/replication/ebpf_forwarder_main.c $(SRC_DIR)/replication/ebpf_forwarder.c $(SRC_DIR)/core/config.c
	@mkdir -p $(BPF_DIR)
	$(CC) -O2 -g -DUSE_JEMALLOC $(INCLUDES) $^ $(EBPF_LIBS) -o $@

ebpf: $(BPF_OBJ) $(BPF_FWD)
	@echo "eBPF 编译完成！（BPF程序 + forwarder）"

# ============================================================================
# 测试工具
# ============================================================================
test:
	$(CC) -O2 test/hiredis_test.c -o kv_client -lhiredis $(THREAD_LIBS)

bench:
	$(CC) -O2 test/benchmark.c -o test/benchmark

# ============================================================================
# 单元测试
# ============================================================================
$(UNIT_DIR):
	@mkdir -p $@

list-unit: | $(UNIT_DIR)
	$(CC) -O2 -g $(SRC_DIR)/engine/list.c test/test_list_unit.c $(INCLUDES) \
		-o $(UNIT_DIR)/test_list_unit
	./$(UNIT_DIR)/test_list_unit

list-unit-asan: | $(UNIT_DIR)
	$(CC) -O1 -g -fsanitize=address -fno-omit-frame-pointer \
		$(SRC_DIR)/engine/list.c test/test_list_unit.c $(INCLUDES) \
		-o $(UNIT_DIR)/test_list_unit_asan
	ASAN_OPTIONS=detect_leaks=1 ./$(UNIT_DIR)/test_list_unit_asan

repl-unit: | $(UNIT_DIR)
	$(CC) -O2 -g $(SRC_DIR)/replication/repl_backlog.c test/test_repl_backlog.c $(INCLUDES) \
		-o $(UNIT_DIR)/test_repl_backlog $(THREAD_LIBS)
	./$(UNIT_DIR)/test_repl_backlog

repl-unit-asan: | $(UNIT_DIR)
	$(CC) -O1 -g -fsanitize=address -fno-omit-frame-pointer \
		$(SRC_DIR)/replication/repl_backlog.c test/test_repl_backlog.c $(INCLUDES) \
		-o $(UNIT_DIR)/test_repl_backlog_asan $(THREAD_LIBS)
	ASAN_OPTIONS=detect_leaks=1 ./$(UNIT_DIR)/test_repl_backlog_asan

repl-table-unit: | $(UNIT_DIR)
	$(CC) -O2 -g $(SRC_DIR)/replication/repl_table.c $(SRC_DIR)/replication/repl_backlog.c \
		test/test_repl_table.c $(INCLUDES) \
		-o $(UNIT_DIR)/test_repl_table $(THREAD_LIBS)
	./$(UNIT_DIR)/test_repl_table

repl-table-unit-asan: | $(UNIT_DIR)
	$(CC) -O1 -g -fsanitize=address -fno-omit-frame-pointer \
		$(SRC_DIR)/replication/repl_table.c $(SRC_DIR)/replication/repl_backlog.c \
		test/test_repl_table.c $(INCLUDES) \
		-o $(UNIT_DIR)/test_repl_table_asan $(THREAD_LIBS)
	ASAN_OPTIONS=detect_leaks=1 ./$(UNIT_DIR)/test_repl_table_asan

# 功能 / 并发 / 持久化验收（自动起停服务，端口 6390/6395）
test-list: $(TARGET)
	./scripts/run_list_tests.sh

# ============================================================================
# 清理
# ============================================================================
clean:
	rm -rf $(BUILD_DIR)
	rm -f $(TARGET) $(DEBUG_TARGET) $(SLAVE_TARGET) $(NOJE_TARGET) \
		kv_client test/benchmark
	@echo "清理完成！"

.PHONY: all compile compile_debug compile_nojemalloc ebpf clean test bench \
	test-list list-unit list-unit-asan repl-unit repl-unit-asan \
	repl-table-unit repl-table-unit-asan nojemalloc
