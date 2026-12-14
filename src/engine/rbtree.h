#ifndef _RBTREE_H
#define _RBTREE_H

#include <stdbool.h>
#include <stddef.h>

/************************ 通用配置与类型定义 ************************/
// 颜色枚举（替代宏定义，类型更安全）
typedef enum {
  KVS_RBTREE_COLOR_RED = 0,
  KVS_RBTREE_COLOR_BLACK = 1
} KvsRbtreeColor;

// 错误码枚举（替代魔法数字，语义清晰）
typedef enum {
  KVS_RBTREE_SUCCESS = 0,            // 操作成功
  KVS_RBTREE_ERR_INVALID_PARAM = -1, // 无效参数
  KVS_RBTREE_ERR_MEM_ALLOC = -2,     // 内存分配失败
  KVS_RBTREE_ERR_KEY_NOT_EXIST = 1,  // 键不存在
  KVS_RBTREE_ERR_KEY_EXIST = 2       // 键已存在（可选）
} KvsRbtreeErrCode;

// 键比较函数指针（支持自定义键类型，解耦宏开关）
typedef int (*KvsRbtreeKeyCmpFunc)(const void *key1, const void *key2);

// 遍历回调函数（解耦打印逻辑，增强扩展性）
typedef void (*KvsRbtreeTraverseFunc)(const void *key, const void *value,
                                      KvsRbtreeColor color, void *user_data);

/************************ 红黑树节点/树结构定义 ************************/
// 前置声明（隐藏内部实现，提升封装性）
typedef struct _KvsRbtreeNode KvsRbtreeNode;
typedef struct _KvsRbtree KvsRbtree;

// 红黑树节点结构体（重命名提升语义）
struct _KvsRbtreeNode {
  KvsRbtreeColor color;  // 节点颜色
  KvsRbtreeNode *left;   // 左孩子
  KvsRbtreeNode *right;  // 右孩子
  KvsRbtreeNode *parent; // 父节点
  void *key;             // 键（支持任意类型）
  void *value;           // 值（支持任意类型）
};

// 红黑树核心结构体（新增比较函数、空节点，增强扩展性）
struct _KvsRbtree {
  KvsRbtreeNode *root;         // 根节点
  KvsRbtreeNode *nil;          // 哨兵节点（替代NULL，简化边界处理）
  KvsRbtreeKeyCmpFunc key_cmp; // 键比较函数
  int count;                   // 已存储的 kv 对数量
};

// 对外暴露的红黑树类型别名（保持兼容）
typedef struct _KvsRbtree kvs_rbtree_t;

/************************ 内存管理接口（可自定义实现） ************************/
void *kvs_malloc(size_t size);
void kvs_free(void *ptr);

/************************ 红黑树核心操作接口 ************************/
/* 创建红黑树（字符串键）；返回 KVS_RBTREE_* 错误码 */
KvsRbtreeErrCode rbtree_create(kvs_rbtree_t *inst);

/* 销毁红黑树，释放所有节点 */
void rbtree_destroy(kvs_rbtree_t *inst);

/* 设置键值（存在则覆盖）；返回 KVS_RBTREE_* 错误码 */
KvsRbtreeErrCode rbtree_set(kvs_rbtree_t *inst, const char *key,
                                const char *value);

/* 长度感知版本：key/value 可为二进制；get 返回 malloc 拷贝，调用方 free */
KvsRbtreeErrCode rbtree_set_len(kvs_rbtree_t *inst, const void *key,
                                size_t klen, const void *value, size_t vlen);
char *rbtree_get_len(kvs_rbtree_t *inst, const void *key, size_t klen,
                     size_t *vlen);
KvsRbtreeErrCode rbtree_del_len(kvs_rbtree_t *inst, const void *key,
                                size_t klen);
KvsRbtreeErrCode rbtree_mod_len(kvs_rbtree_t *inst, const void *key,
                                size_t klen, const void *new_value,
                                size_t vlen);
int rbtree_exist_len(kvs_rbtree_t *inst, const void *key, size_t klen);

/* 获取键对应的值（拷贝，调用方 free）；失败返回 NULL */
char *rbtree_get(kvs_rbtree_t *inst, const char *key);

/* 删除键值对；返回 KVS_RBTREE_* 错误码 */
KvsRbtreeErrCode rbtree_del(kvs_rbtree_t *inst, const char *key);

/* 修改已有键的值；返回 KVS_RBTREE_* 错误码 */
KvsRbtreeErrCode rbtree_mod(kvs_rbtree_t *inst, const char *key,
                                const char *new_value);

/* 检查键是否存在；0 存在，1 不存在，-1 参数错误 */
int rbtree_exist(kvs_rbtree_t *inst, const char *key);

/* 中序遍历，对每个节点调用 callback */
void rbtree_traverse(kvs_rbtree_t *inst, KvsRbtreeTraverseFunc callback,
                         void *user_data);

#endif // _KVS_RBTREE_H