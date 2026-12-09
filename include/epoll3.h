#ifndef EPOLL3_H
#define EPOLL3_H
#include <stddef.h>

/* 事件循环：注册、就绪、派发。
 * 容量通过 EP3_CAP 在编译期指定，默认 8，须为 2 的幂；
 * 验收覆盖 8 到 131072 的每一个 2 的幂档位。 */
#ifndef EP3_CAP
#define EP3_CAP 8
#endif
/* 哈希表容量为条目容量的两倍：探测序列中永远存在空槽，
 * 表满时也能正确区分"fd 不存在"和"哈希冲突"。 */
#define EP3_HASH_CAP (EP3_CAP * 2)
#define EP3_EMPTY (-1)

typedef struct { int fd; unsigned events; int ready; } ep3ent_t;
typedef struct {
    ep3ent_t e[EP3_CAP];
    int n;
    /* 就绪队列：就绪一次入队一次，派发即出队并清 ready，
     * 同一 fd 在再次就绪前不会重复出现。 */
    int head, tail, count;
    int ring[EP3_CAP];
    /* fd -> 槽位的开放寻址哈希，EP3_EMPTY 为空槽。 */
    int index[EP3_HASH_CAP];
} ep3_t;

void ep3_init(ep3_t *e);
int  ep3_add(ep3_t *e, int fd, unsigned events);
/* 通知 fd 就绪：重复通知在派发前合并，只入队一次。 */
int  ep3_notify(ep3_t *e, int fd);
/* 取一批就绪 fd，取走即清就绪；返回派发条数。 */
int  ep3_ready(ep3_t *e, int *fds, int cap);
/* 当前尚未派发的就绪条数，派发完应回到 0。 */
int  ep3_pending(const ep3_t *e);
#endif
