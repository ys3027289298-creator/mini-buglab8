#include <stddef.h>
/* 变更通知：按路径注册监听。 */
#define IN2 8
typedef struct { char path[32]; unsigned mask; int used; } in2ent_t;
typedef struct { in2ent_t e[IN2]; } in2tab_t;
void in2_init(in2tab_t *t);
int  in2_add(in2tab_t *t, const char *path, unsigned mask);
int  in2_match(const in2tab_t *t, const char *path);
