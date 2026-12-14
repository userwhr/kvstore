#include "config.h"
#include <strings.h>

KvConfig g_config;

#define YAML_MAX_DEPTH 8
#define YAML_MAX_KEY 64

typedef struct {
  int indent;
  char key[YAML_MAX_KEY];
} yaml_level_t;

static char *trim(char *s) {
  if (!s)
    return NULL;
  while (isspace((unsigned char)*s))
    s++;
  char *end = s + strlen(s);
  while (end > s && isspace((unsigned char)end[-1]))
    end--;
  *end = '\0';
  return s;
}

static void unquote(char *s) {
  size_t len = strlen(s);
  if (len >= 2 && ((s[0] == '"' && s[len - 1] == '"') ||
                   (s[0] == '\'' && s[len - 1] == '\''))) {
    memmove(s, s + 1, len - 2);
    s[len - 2] = '\0';
  }
}

static int parse_bool_value(const char *value) {
  if (!value)
    return 0;
  if (strcasecmp(value, "yes") == 0 || strcasecmp(value, "true") == 0 ||
      strcmp(value, "1") == 0 || strcasecmp(value, "on") == 0)
    return 1;
  if (strcasecmp(value, "no") == 0 || strcasecmp(value, "false") == 0 ||
      strcmp(value, "0") == 0 || strcasecmp(value, "off") == 0)
    return 0;
  return atoi(value);
}

static int parse_size_value(const char *value) {
  char *end = NULL;
  long long n = strtoll(value, &end, 10);
  if (end == value || n <= 0)
    return -1;

  while (*end && isspace((unsigned char)*end))
    end++;
  if (*end) {
    if (strcasecmp(end, "k") == 0 || strcasecmp(end, "kb") == 0)
      n *= 1024;
    else if (strcasecmp(end, "m") == 0 || strcasecmp(end, "mb") == 0)
      n *= 1024 * 1024;
    else if (strcasecmp(end, "g") == 0 || strcasecmp(end, "gb") == 0)
      n *= 1024 * 1024 * 1024;
    else
      return -1;
  }

  if (n < 1024)
    n = 1024;
  if (n > 1024LL * 1024 * 1024)
    n = 1024LL * 1024 * 1024;
  return (int)n;
}

/* 去掉行尾注释；引号内的 # 保留 */
static void strip_comment(char *s) {
  int quote = 0;
  for (char *p = s; *p; p++) {
    if ((*p == '"' || *p == '\'') && (p == s || p[-1] != '\\')) {
      if (quote == 0)
        quote = *p;
      else if (quote == *p)
        quote = 0;
    } else if (*p == '#' && quote == 0 &&
               (p == s || isspace((unsigned char)p[-1]))) {
      *p = '\0';
      break;
    }
  }
}

/* 返回引号外的第一个冒号 */
static char *find_colon(char *s) {
  int quote = 0;
  for (char *p = s; *p; p++) {
    if ((*p == '"' || *p == '\'') && (p == s || p[-1] != '\\')) {
      if (quote == 0)
        quote = *p;
      else if (quote == *p)
        quote = 0;
    } else if (*p == ':' && quote == 0) {
      return p;
    }
  }
  return NULL;
}

static void lowercase(char *s) {
  for (; *s; s++)
    *s = (char)tolower((unsigned char)*s);
}

/* 把展开后的路径映射到 KvConfig */
static void apply_key(const char *path, char *value, KvConfig *cfg) {
  char key[256];
  snprintf(key, sizeof(key), "%s", path);
  lowercase(key);
  value = trim(value);
  strip_comment(value);
  value = trim(value);
  unquote(value);

  if (strcmp(key, "server.port") == 0 || strcmp(key, "port") == 0)
    cfg->port = atoi(value);
  else if (strcmp(key, "server.io_threads") == 0 ||
           strcmp(key, "io_threads") == 0)
    cfg->io_threads = atoi(value);
  else if (strcmp(key, "server.max_bulk_len") == 0 ||
           strcmp(key, "max_bulk_len") == 0) {
    int v = parse_size_value(value);
    if (v > 0)
      cfg->max_bulk_len = v;
  } else if (strcmp(key, "server.buffer_length") == 0 ||
             strcmp(key, "buffer_length") == 0)
    cfg->buffer_length = atoi(value);
  else if (strcmp(key, "persistence.rdb") == 0 ||
           strcmp(key, "enable_full_persist") == 0)
    cfg->enable_full_persist = parse_bool_value(value);
  else if (strcmp(key, "persistence.rdb_path") == 0 ||
           strcmp(key, "log_path") == 0)
    snprintf(cfg->log_path, sizeof(cfg->log_path), "%s", value);
  else if (strcmp(key, "persistence.rocksdb") == 0 ||
           strcmp(key, "enable_rocksdb_persist") == 0)
    cfg->enable_rocksdb = parse_bool_value(value);
  else if (strcmp(key, "persistence.rocksdb_path") == 0 ||
           strcmp(key, "rocksdb_path") == 0)
    snprintf(cfg->rocksdb_path, sizeof(cfg->rocksdb_path), "%s", value);
  else if (strcmp(key, "persistence.rocksdb_sync") == 0 ||
           strcmp(key, "rocksdb_sync") == 0) {
    if (strcasecmp(value, "always") == 0)
      cfg->rocksdb_sync = 2;
    else if (strcasecmp(value, "everysec") == 0)
      cfg->rocksdb_sync = 1;
    else
      cfg->rocksdb_sync = 0;
  } else if (strcmp(key, "structures.rbtree") == 0 ||
             strcmp(key, "enable_rbtree") == 0)
    cfg->enable_rbtree = parse_bool_value(value);
  else if (strcmp(key, "structures.hash") == 0 ||
           strcmp(key, "enable_hash") == 0)
    cfg->enable_hash = parse_bool_value(value);
  else if (strcmp(key, "structures.skiplist") == 0 ||
           strcmp(key, "enable_skiplist") == 0)
    cfg->enable_skiplist = parse_bool_value(value);
  else if (strcmp(key, "structures.list") == 0 ||
           strcmp(key, "enable_list") == 0)
    cfg->enable_list = parse_bool_value(value);
  else if (strcmp(key, "replication.enabled") == 0 ||
           strcmp(key, "enable_slave") == 0)
    cfg->enable_slave = parse_bool_value(value);
  else if (strcmp(key, "replication.master_ip") == 0 ||
           strcmp(key, "slave_of_ip") == 0)
    snprintf(cfg->slave_of_ip, sizeof(cfg->slave_of_ip), "%s", value);
  else if (strcmp(key, "replication.master_port") == 0 ||
           strcmp(key, "slave_of_port") == 0)
    cfg->slave_of_port = atoi(value);
  else if (strcmp(key, "replication.rdma_port") == 0 ||
           strcmp(key, "slave_rdma_port") == 0)
    cfg->slave_rdma_port = atoi(value);
  else if (strcmp(key, "replication.max_slaves") == 0 ||
           strcmp(key, "max_slaves") == 0)
    cfg->max_slaves = atoi(value);

}

/* 兼容旧格式：KEY VALUE（没有冒号） */
static void parse_legacy_line(char *line, KvConfig *cfg) {
  char *sep = line;
  while (*sep && !isspace((unsigned char)*sep))
    sep++;
  if (*sep == '\0')
    return;
  *sep = '\0';
  char *key = trim(line);
  char *value = trim(sep + 1);
  apply_key(key, value, cfg);
}

static void parse_line(char *line, yaml_level_t *stack, int *depth,
                       KvConfig *cfg) {
  /* 计算缩进：只支持空格，tab 按 2 空格处理 */
  int indent = 0;
  char *p = line;
  while (*p == ' ' || *p == '\t') {
    indent += (*p == '\t') ? 2 : 1;
    p++;
  }
  p = trim(p);
  if (*p == '\0' || *p == '#')
    return;
  if (strcmp(p, "---") == 0)
    return;

  strip_comment(p);
  p = trim(p);
  if (*p == '\0')
    return;

  /* 旧式 KEY VALUE：没有冒号，直接按顶层键处理 */
  char *colon = find_colon(p);
  if (!colon) {
    parse_legacy_line(p, cfg);
    return;
  }

  while (*depth > 0 && indent <= stack[*depth - 1].indent)
    (*depth)--;

  *colon = '\0';
  char *key = trim(p);
  char *value = trim(colon + 1);
  if (*key == '\0')
    return;
  unquote(key);

  if (*value == '\0') {
    if (*depth < YAML_MAX_DEPTH) {
      stack[*depth].indent = indent;
      snprintf(stack[*depth].key, sizeof(stack[*depth].key), "%s", key);
      (*depth)++;
    }
    return;
  }

  char path[256] = {0};
  for (int i = 0; i < *depth; i++) {
    if (i > 0)
      strncat(path, ".", sizeof(path) - strlen(path) - 1);
    strncat(path, stack[i].key, sizeof(path) - strlen(path) - 1);
  }
  if (*path)
    strncat(path, ".", sizeof(path) - strlen(path) - 1);
  strncat(path, key, sizeof(path) - strlen(path) - 1);

  apply_key(path, value, cfg);
}

int load_config(const char *config_path) {
  memset(&g_config, 0, sizeof(KvConfig));

  strcpy(g_config.log_path, "./log/full_log.txt");
  g_config.enable_rocksdb = 0;
  strcpy(g_config.rocksdb_path, "./log/rocksdb");
  g_config.rocksdb_sync = 1;
  g_config.enable_rbtree = 1;
  g_config.enable_hash = 1;
  g_config.enable_skiplist = 1;
  g_config.enable_list = 1;
  g_config.port = 6379;
  g_config.max_slaves = 16;
  g_config.io_threads = 1;
  g_config.max_bulk_len = 16 * 1024 * 1024;
  strcpy(g_config.slave_of_ip, "127.0.0.1");
  g_config.slave_of_port = 6379;
  g_config.slave_rdma_port = 6380;

  FILE *fp = fopen(config_path, "r");
  if (!fp) {
    perror("fopen config file failed");
    return -1;
  }

  char line[1024];
  yaml_level_t stack[YAML_MAX_DEPTH];
  int depth = 0;
  while (fgets(line, sizeof(line), fp))
    parse_line(line, stack, &depth, &g_config);

  fclose(fp);

  /* 从节点不写本地持久化，放在所有配置解析完之后统一覆盖 */
  if (g_config.enable_slave) {
    g_config.enable_full_persist = 0;
    g_config.enable_rocksdb = 0;
  }
  return 0;
}
