CC = gcc
CLANG = clang
TARGET = kvstore
LINK =$(BUILD)array.o $(BUILD)reactor.o $(BUILD)rbtree.o \
	$(BUILD)hash.o $(BUILD)skiplist.o $(BUILD)list.o \
	$(BUILD)kvstore.o $(BUILD)kvs_persist.o $(BUILD)Cmd.o\
	$(BUILD)kvs_mempool.o $(BUILD)resp.o $(BUILD)io_uringTodesk.o \
	$(BUILD)traversal.o $(BUILD)config.o $(BUILD)rdma_replication.o \
	$(BUILD)master_service.o $(BUILD)slave_service.o $(BUILD)ebpf_forwarder.o \
	$(BUILD)slave_manager.o $(BUILD)repl_backlog.o $(BUILD)repl_table.o \
	$(BUILD)thread_pool.o $(BUILD)kvs_rocksdb.o
RDMA_LIBS = -libverbs -lrdmacm
THREAD_LIBS = -lpthread
Jemalloc = -ljemalloc
Include_path = ./include/
SRC = ./src/
BUILD = ./build/
EBPF_BUILD = ./build/ebpf/
BPF_CFLAGS = -O2 -target bpf -g
BPF_HEADERS = -I/usr/include/x86_64-linux-gnu
EBPF_LIBS = -lbpf -lelf -lz

kvstore:compile ebpf
	$(CC) main.c $(LINK) -I ./include/ -luring $(RDMA_LIBS) $(THREAD_LIBS) $(EBPF_LIBS) $(Jemalloc) -lrocksdb -o kvstore
debug:compile_debug ebpf
	$(CC) -g main.c $(LINK) -I ./include/ -luring $(RDMA_LIBS) $(THREAD_LIBS) $(EBPF_LIBS) $(Jemalloc) -lrocksdb -o debug
slave:compile
	$(CC) main.c $(LINK) -I ./include/ -luring $(RDMA_LIBS) $(THREAD_LIBS) $(EBPF_LIBS) $(Jemalloc) -lrocksdb -o slave
nojemalloc:compile_nojemalloc ebpf
	$(CC) main.c $(LINK) -I ./include/ -luring $(RDMA_LIBS) $(THREAD_LIBS) $(EBPF_LIBS) -lrocksdb -o noje
test:
	gcc -O2 hiredis_test.c -o kv_client -lhiredis -lpthread
bench:
	gcc -O2 test/benchmark.c -o test/benchmark

# ===================== List 单元测试（FEAT-001） =====================
list-unit:
	$(CC) -O2 -g $(SRC)list.c test/test_list_unit.c -I $(Include_path) -o $(BUILD)test_list_unit
	./$(BUILD)test_list_unit

list-unit-asan:
	$(CC) -O1 -g -fsanitize=address -fno-omit-frame-pointer $(SRC)list.c 		test/test_list_unit.c -I $(Include_path) -o $(BUILD)test_list_unit_asan
	ASAN_OPTIONS=detect_leaks=1 ./$(BUILD)test_list_unit_asan

# ===================== 复制 backlog 单元测试 =====================
repl-unit:
	$(CC) -O2 -g $(SRC)repl_backlog.c test/test_repl_backlog.c -I $(Include_path) -o $(BUILD)test_repl_backlog -lpthread
	./$(BUILD)test_repl_backlog

repl-unit-asan:
	$(CC) -O1 -g -fsanitize=address -fno-omit-frame-pointer $(SRC)repl_backlog.c test/test_repl_backlog.c -I $(Include_path) -o $(BUILD)test_repl_backlog_asan -lpthread
	ASAN_OPTIONS=detect_leaks=1 ./$(BUILD)test_repl_backlog_asan

repl-table-unit:
	$(CC) -O2 -g $(SRC)repl_table.c $(SRC)repl_backlog.c test/test_repl_table.c -I $(Include_path) -o $(BUILD)test_repl_table -lpthread
	./$(BUILD)test_repl_table

repl-table-unit-asan:
	$(CC) -O1 -g -fsanitize=address -fno-omit-frame-pointer $(SRC)repl_table.c $(SRC)repl_backlog.c test/test_repl_table.c -I $(Include_path) -o $(BUILD)test_repl_table_asan -lpthread
	ASAN_OPTIONS=detect_leaks=1 ./$(BUILD)test_repl_table_asan

# 功能 / 并发 / 持久化验收（自动起停服务，端口 6390/6395）
test-list: kvstore
	./scripts/run_list_tests.sh

# ===================== eBPF 增量同步 =====================
ebpf: $(EBPF_BUILD)ebpf_inc_sync.o $(EBPF_BUILD)ebpf_forwarder_main
	@echo "eBPF 编译完成！（BPF程序 + forwarder）"

$(EBPF_BUILD)ebpf_inc_sync.o: $(SRC)XDP.bpf.c
	@mkdir -p $(EBPF_BUILD)
	$(CLANG) $(BPF_CFLAGS) $(BPF_HEADERS) -c $< -o $@

$(EBPF_BUILD)ebpf_forwarder_main: $(SRC)ebpf_forwarder_main.c $(SRC)ebpf_forwarder.c $(SRC)config.c
	@mkdir -p $(EBPF_BUILD)
	$(CC) -O2 -g -DUSE_JEMALLOC $^ -I $(Include_path) $(EBPF_LIBS) -o $@

# =========================================================

compile:
	gcc -O2 -DUSE_JEMALLOC -c $(SRC)array.c -o $(BUILD)array.o -I $(Include_path) && \
	gcc -O2 -DUSE_JEMALLOC -c $(SRC)reactor.c -o $(BUILD)reactor.o -I $(Include_path) && \
	gcc -O2 -DUSE_JEMALLOC -c $(SRC)rbtree.c -o $(BUILD)rbtree.o -I $(Include_path) && \
	gcc -O2 -DUSE_JEMALLOC -c $(SRC)hash.c -o $(BUILD)hash.o -I $(Include_path) && \
	gcc -O2 -DUSE_JEMALLOC -c $(SRC)skiplist.c -o $(BUILD)skiplist.o -I $(Include_path) && \
	gcc -O2 -DUSE_JEMALLOC -c $(SRC)list.c -o $(BUILD)list.o -I $(Include_path) && \
	gcc -O2 -DUSE_JEMALLOC -c $(SRC)kvstore.c -o $(BUILD)kvstore.o -I $(Include_path) && \
	gcc -O2 -DUSE_JEMALLOC -c $(SRC)kvs_persist.c -o $(BUILD)kvs_persist.o -I $(Include_path) && \
	gcc -O2 -DUSE_JEMALLOC -c $(SRC)kvs_mempool.c -o $(BUILD)kvs_mempool.o -I $(Include_path) && \
	gcc -O2 -DUSE_JEMALLOC -c $(SRC)resp.c -o $(BUILD)resp.o -I $(Include_path) && \
	gcc -O2 -DUSE_JEMALLOC -c $(SRC)Cmd.c -o $(BUILD)Cmd.o && \
	gcc -O2 -DUSE_JEMALLOC -c $(SRC)io_uringTodesk.c -o $(BUILD)io_uringTodesk.o -I $(Include_path) && \
	gcc -O2 -DUSE_JEMALLOC -c $(SRC)traversal.c -o $(BUILD)traversal.o -I $(Include_path) && \
	gcc -O2 -DUSE_JEMALLOC -c $(SRC)config.c -o $(BUILD)config.o -I $(Include_path) && \
	gcc -O2 -DUSE_JEMALLOC -c $(SRC)rdma_replication.c -o $(BUILD)rdma_replication.o -I $(Include_path) && \
	gcc -O2 -DUSE_JEMALLOC -c $(SRC)master_service.c -o $(BUILD)master_service.o -I $(Include_path) && \
	gcc -O2 -DUSE_JEMALLOC -c $(SRC)slave_service.c -o $(BUILD)slave_service.o -I $(Include_path) && \
	gcc -O2 -DUSE_JEMALLOC -c $(SRC)ebpf_forwarder.c -o $(BUILD)ebpf_forwarder.o -I $(Include_path) && \
	gcc -O2 -DUSE_JEMALLOC -c $(SRC)repl_backlog.c -o $(BUILD)repl_backlog.o -I $(Include_path) && \
	gcc -O2 -DUSE_JEMALLOC -c $(SRC)repl_table.c -o $(BUILD)repl_table.o -I $(Include_path) && \
	gcc -O2 -DUSE_JEMALLOC -c $(SRC)slave_manager.c -o $(BUILD)slave_manager.o -I $(Include_path) && \
	gcc -O2 -DUSE_JEMALLOC -c $(SRC)thread_pool.c -o $(BUILD)thread_pool.o -I $(Include_path) && \
	gcc -O2 -DUSE_JEMALLOC -c $(SRC)kvs_rocksdb.c -o $(BUILD)kvs_rocksdb.o -I $(Include_path)

compile_debug:
	gcc -O2 -g -DUSE_JEMALLOC -c $(SRC)array.c -o $(BUILD)array.o -I $(Include_path) && \
	gcc -O2 -g -DUSE_JEMALLOC -c $(SRC)reactor.c -o $(BUILD)reactor.o -I $(Include_path) && \
	gcc -O2 -g -DUSE_JEMALLOC -c $(SRC)rbtree.c -o $(BUILD)rbtree.o -I $(Include_path) && \
	gcc -O2 -g -DUSE_JEMALLOC -c $(SRC)hash.c -o $(BUILD)hash.o -I $(Include_path) && \
	gcc -O2 -g -DUSE_JEMALLOC -c $(SRC)skiplist.c -o $(BUILD)skiplist.o -I $(Include_path) && \
	gcc -O2 -g -DUSE_JEMALLOC -c $(SRC)list.c -o $(BUILD)list.o -I $(Include_path) && \
	gcc -O2 -g -DUSE_JEMALLOC -c $(SRC)kvstore.c -o $(BUILD)kvstore.o -I $(Include_path) && \
	gcc -O2 -g -DUSE_JEMALLOC -c $(SRC)kvs_persist.c -o $(BUILD)kvs_persist.o -I $(Include_path) && \
	gcc -O2 -g -DUSE_JEMALLOC -c $(SRC)kvs_mempool.c -o $(BUILD)kvs_mempool.o -I $(Include_path) && \
	gcc -O2 -g -DUSE_JEMALLOC -c $(SRC)resp.c -o $(BUILD)resp.o -I $(Include_path) && \
	gcc -O2 -g -DUSE_JEMALLOC -c $(SRC)Cmd.c -o $(BUILD)Cmd.o && \
	gcc -O2 -g -DUSE_JEMALLOC -c $(SRC)io_uringTodesk.c -o $(BUILD)io_uringTodesk.o -I $(Include_path) && \
	gcc -O2 -g -DUSE_JEMALLOC -c $(SRC)traversal.c -o $(BUILD)traversal.o -I $(Include_path) && \
	gcc -O2 -g -DUSE_JEMALLOC -c $(SRC)config.c -o $(BUILD)config.o -I $(Include_path) && \
	gcc -O2 -g -DUSE_JEMALLOC -c $(SRC)rdma_replication.c -o $(BUILD)rdma_replication.o -I $(Include_path) && \
	gcc -O2 -g -DUSE_JEMALLOC -c $(SRC)master_service.c -o $(BUILD)master_service.o -I $(Include_path) && \
	gcc -O2 -g -DUSE_JEMALLOC -c $(SRC)slave_service.c -o $(BUILD)slave_service.o -I $(Include_path) && \
	gcc -O2 -g -DUSE_JEMALLOC -c $(SRC)ebpf_forwarder.c -o $(BUILD)ebpf_forwarder.o -I $(Include_path) && \
	gcc -O2 -g -DUSE_JEMALLOC -c $(SRC)repl_backlog.c -o $(BUILD)repl_backlog.o -I $(Include_path) && \
	gcc -O2 -g -DUSE_JEMALLOC -c $(SRC)repl_table.c -o $(BUILD)repl_table.o -I $(Include_path) && \
	gcc -O2 -g -DUSE_JEMALLOC -c $(SRC)slave_manager.c -o $(BUILD)slave_manager.o -I $(Include_path) && \
	gcc -O2 -g -DUSE_JEMALLOC -c $(SRC)thread_pool.c -o $(BUILD)thread_pool.o -I $(Include_path) && \
	gcc -O2 -g -DUSE_JEMALLOC -c $(SRC)kvs_rocksdb.c -o $(BUILD)kvs_rocksdb.o -I $(Include_path)

clean:
	rm -f kvstore debug noje kv_client test/benchmark
	rm -f $(BUILD)*.o
	rm -f $(EBPF_BUILD)*.o
	@echo "清理完成！"

compile_nojemalloc:
	gcc -O2 -c $(SRC)array.c -o $(BUILD)array.o -I $(Include_path) && \
	gcc -O2 -c $(SRC)reactor.c -o $(BUILD)reactor.o -I $(Include_path) && \
	gcc -O2 -c $(SRC)rbtree.c -o $(BUILD)rbtree.o -I $(Include_path) && \
	gcc -O2 -c $(SRC)hash.c -o $(BUILD)hash.o -I $(Include_path) && \
	gcc -O2 -c $(SRC)skiplist.c -o $(BUILD)skiplist.o -I $(Include_path) && \
	gcc -O2 -c $(SRC)list.c -o $(BUILD)list.o -I $(Include_path) && \
	gcc -O2 -c $(SRC)kvstore.c -o $(BUILD)kvstore.o -I $(Include_path) && \
	gcc -O2 -c $(SRC)kvs_persist.c -o $(BUILD)kvs_persist.o -I $(Include_path) && \
	gcc -O2 -c $(SRC)kvs_mempool.c -o $(BUILD)kvs_mempool.o -I $(Include_path) && \
	gcc -O2 -c $(SRC)resp.c -o $(BUILD)resp.o -I $(Include_path) && \
	gcc -O2 -c $(SRC)Cmd.c -o $(BUILD)Cmd.o && \
	gcc -O2 -c $(SRC)io_uringTodesk.c -o $(BUILD)io_uringTodesk.o -I $(Include_path) && \
	gcc -O2 -c $(SRC)traversal.c -o $(BUILD)traversal.o -I $(Include_path) && \
	gcc -O2 -c $(SRC)config.c -o $(BUILD)config.o -I $(Include_path) && \
	gcc -O2 -c $(SRC)rdma_replication.c -o $(BUILD)rdma_replication.o -I $(Include_path) && \
	gcc -O2 -c $(SRC)master_service.c -o $(BUILD)master_service.o -I $(Include_path) && \
	gcc -O2 -c $(SRC)slave_service.c -o $(BUILD)slave_service.o -I $(Include_path) && \
	gcc -O2 -c $(SRC)ebpf_forwarder.c -o $(BUILD)ebpf_forwarder.o -I $(Include_path) && \
	gcc -O2 -c $(SRC)repl_backlog.c -o $(BUILD)repl_backlog.o -I $(Include_path) && \
	gcc -O2 -c $(SRC)repl_table.c -o $(BUILD)repl_table.o -I $(Include_path) && \
	gcc -O2 -c $(SRC)slave_manager.c -o $(BUILD)slave_manager.o -I $(Include_path) && \
	gcc -O2 -c $(SRC)thread_pool.c -o $(BUILD)thread_pool.o -I $(Include_path) && \
	gcc -O2 -c $(SRC)kvs_rocksdb.c -o $(BUILD)kvs_rocksdb.o -I $(Include_path)
