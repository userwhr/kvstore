#include "startup.h"
#include "config.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static char g_boot_id[17] = "0000000000000000";

static const char *BANNER =
    "================================================================================\n"
    "  █   █ █   █  ███  █████  ███  ████  █████\n"
    "  █  █  █   █ █       █   █   █ █   █ █\n"
    "  ███   █   █  ██     █   █   █ ████  ███\n"
    "  █  █   █ █     █    █   █   █ █  █  █\n"
    "  █   █   █   ███     █    ███  █   █ █████\n"
    "================================================================================\n";

/* 生成 64bit 随机 boot id；失败时用时间/PID 兜底 */
static void make_boot_id(void) {
  unsigned char b[8];
  int ok = 0;

  FILE *f = fopen("/dev/urandom", "rb");
  if (f) {
    ok = fread(b, 1, sizeof(b), f) == sizeof(b);
    fclose(f);
  }
  if (!ok) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    unsigned long v = (unsigned long)tv.tv_sec ^
                      ((unsigned long)tv.tv_usec << 16) ^
                      (unsigned long)getpid();
    for (int i = 0; i < 8; i++)
      b[i] = (unsigned char)(v >> (i * 8));
  }

  for (int i = 0; i < 8; i++)
    snprintf(g_boot_id + i * 2, 3, "%02x", b[i]);
}

const char *startup_boot_id(void) { return g_boot_id; }

void startup_banner(void) {
  make_boot_id();
  fputs(BANNER, stdout);
  printf("  KVSTORE %s  ·  In-memory key-value store\n", KVSTORE_VERSION);
  printf("  Boot ID: %s\n\n", g_boot_id);
  fflush(stdout);
}

static void log_v(FILE *out, const char *level, const char *fmt, va_list ap) {
  struct timeval tv;
  gettimeofday(&tv, NULL);

  struct tm tm;
  localtime_r(&tv.tv_sec, &tm);
  char ts[32];
  strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm);

  fprintf(out, "%s.%03ld [%s] ", ts, (long)(tv.tv_usec / 1000), level);
  vfprintf(out, fmt, ap);
  fputc('\n', out);
  fflush(out);
}

void log_info(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  log_v(stdout, "INFO", fmt, ap);
  va_end(ap);
}

void log_warn(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  log_v(stdout, "WARN", fmt, ap);
  va_end(ap);
}

void log_error(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  log_v(stderr, "ERROR", fmt, ap);
  va_end(ap);
}

static const char *onoff(int v) { return v ? "on" : "off"; }

void startup_config_summary(const char *config_path) {
  const char *sync = g_config.rocksdb_sync == 2   ? "always"
                     : g_config.rocksdb_sync == 1 ? "everysec"
                                                  : "no";

  log_info("Boot ID      : %s", g_boot_id);
  log_info("Version      : %s", KVSTORE_VERSION);
  log_info("Process ID   : %d", (int)getpid());
  log_info("Config file  : %s", config_path);
  log_info("Listen       : 0.0.0.0:%d", g_config.port);
  log_info("Mode         : %s", g_config.enable_slave ? "slave" : "standalone");
  if (g_config.enable_slave)
    log_info("Master       : %s:%d", g_config.slave_of_ip,
             g_config.slave_of_port);
  log_info("IO threads   : %d", g_config.io_threads);
  log_info("Max bulk     : %d bytes (%.1f MB)", g_config.max_bulk_len,
           g_config.max_bulk_len / 1048576.0);

  if (g_config.enable_full_persist)
    log_info("RDB          : on (%s)", g_config.log_path);
  else
    log_info("RDB          : off");

  if (g_config.enable_rocksdb)
    log_info("RocksDB      : on (%s, sync=%s)", g_config.rocksdb_path, sync);
  else
    log_info("RocksDB      : off");

  log_info("Structures   : rbtree=%s hash=%s skiplist=%s list=%s",
           onoff(g_config.enable_rbtree), onoff(g_config.enable_hash),
           onoff(g_config.enable_skiplist), onoff(g_config.enable_list));
  log_info("Build        : %s %s", __DATE__, __TIME__);
}

void startup_ready(int port) {
  log_info("Ready to accept connections on port %d", port);
}
