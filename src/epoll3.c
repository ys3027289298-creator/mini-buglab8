#include "epoll3.h"

/* EP3_CAP 必须是 2 的幂，哈希掩码与环形队列下标都依赖它。 */
#if (EP3_CAP & (EP3_CAP - 1)) != 0
#error "EP3_CAP must be a power of two"
#endif

static int hash_slot(const ep3_t *e, int fd) {
    unsigned h = (unsigned)fd * 2654435761u;
    int s = (int)(h & (EP3_HASH_CAP - 1));
    /* 哈希表负载率最多 50%，探测序列必遇空槽，无需探测计数。 */
    while (e->index[s] != EP3_EMPTY && e->e[e->index[s]].fd != fd)
        s = (s + 1) & (EP3_HASH_CAP - 1);
    return s;
}

void ep3_init(ep3_t *e) {
    e->n = 0;
    e->head = e->tail = e->count = 0;
    for (int i = 0; i < EP3_HASH_CAP; i++) e->index[i] = EP3_EMPTY;
}

int ep3_add(ep3_t *e, int fd, unsigned events) {
    if (e->n >= EP3_CAP) return 0;
    int s = hash_slot(e, fd);
    if (e->index[s] != EP3_EMPTY) return 0;   /* 同一 fd 不重复注册 */
    int slot = e->n++;
    e->e[slot].fd = fd;
    e->e[slot].events = events;
    e->e[slot].ready = 0;                      /* 注册不等于就绪 */
    e->index[s] = slot;
    return 1;
}

int ep3_notify(ep3_t *e, int fd) {
    int s = hash_slot(e, fd);
    if (e->index[s] == EP3_EMPTY) return 0;
    int slot = e->index[s];
    if (e->e[slot].ready) return 1;            /* 已在就绪队列，合并重复通知 */
    e->e[slot].ready = 1;
    e->ring[e->tail] = slot;
    e->tail = (e->tail + 1) & (EP3_CAP - 1);
    e->count++;
    return 1;
}

int ep3_ready(ep3_t *e, int *fds, int cap) {
    int c = 0;
    /* 出队即清 ready：派发一次后该 fd 不再出现，直到下次 notify。
     * cap 截断时剩余条目留在队列里，下次继续派发。 */
    while (e->count > 0 && c < cap) {
        int slot = e->ring[e->head];
        e->head = (e->head + 1) & (EP3_CAP - 1);
        e->count--;
        e->e[slot].ready = 0;
        fds[c++] = e->e[slot].fd;
    }
    return c;
}

int ep3_pending(const ep3_t *e) {
    return e->count;
}
