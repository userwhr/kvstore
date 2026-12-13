#ifndef KVSTORE_STARTUP_H
#define KVSTORE_STARTUP_H

/* 产品版本；发版时改这里即可 */
#ifndef KVSTORE_VERSION
#define KVSTORE_VERSION "1.1.0"
#endif

/* 启动横幅 + 本次进程的唯一标识 */
void startup_banner(void);
const char *startup_boot_id(void);

/* 启动配置摘要 / 就绪日志 */
void startup_config_summary(const char *config_path);
void startup_ready(int port);

/* 统一格式：YYYY-MM-DD HH:MM:SS.mmm [LEVEL] ... */
void log_info(const char *fmt, ...);
void log_warn(const char *fmt, ...);
void log_error(const char *fmt, ...);

#endif
