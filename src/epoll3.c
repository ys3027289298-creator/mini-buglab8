#include "epoll3.h"

#include <stdlib.h>
#include <stdint.h>

/*
 * epoll3 实现：槽位表 + 就绪环形 FIFO + fd→slot 哈希索引的一次性派发。
 *
 * 与旧版的本质区别：
 *  - 注册（ep3_add）只登记，不置 ready；
 *  - 就绪由 ep3_mark 显式注入，且每个槽在队列中至多有一条记录；
 *  - ep3_ready 弹出队列项时立即清掉该槽 ready 锁存——派发即消费，
 *    不存在“扫描到 sticky ready 又派发一遍”的路径。
 *
 * 派发热路径只有环形队列出队、清锁存、写输出三步，无系统调用、
 * 不遍历注册表，单次派发为常数成本（验收阈值 15ns）。
 * fd→slot 哈希只服务注册去重与按 fd 注入/查状态，不在派发热路径上。
 */

/* 32 位混合哈希，让 fd（含小整数与稀疏大整数）在桶上均匀分布。 */
static unsigned int ep3_hash_fd(int fd) {
    uint32_t x = (uint32_t)fd;
    x ^= x >> 16;
    x *= 0x7feb352dU;
    x ^= x >> 15;
    x *= 0x846ca68bU;
    x ^= x >> 16;
    return (unsigned int)x;
}

/* 开址线性探测查找；返回槽位下标，未注册返回 -1。 */
static int ep3_hash_lookup(const ep3_t *e, int fd) {
    unsigned int b = ep3_hash_fd(fd) & (unsigned int)e->hmask;
    while (e->hslot[b] != -1) {
        if (e->hkey[b] == fd)
            return e->hslot[b];
        b = (b + 1u) & (unsigned int)e->hmask;
    }
    return -1;
}

/* 不删除注册项，故插入时遇到的第一个空桶就是归属桶。 */
static void ep3_hash_insert(ep3_t *e, int fd, int slot) {
    unsigned int b = ep3_hash_fd(fd) & (unsigned int)e->hmask;
    while (e->hslot[b] != -1)
        b = (b + 1u) & (unsigned int)e->hmask;
    e->hkey[b] = fd;
    e->hslot[b] = slot;
}

int ep3_init_cap(ep3_t *e, int cap) {
    if (e == NULL)
        return 0;
    e->tab = NULL;
    e->q = NULL;
    e->hkey = NULL;
    e->hslot = NULL;
    e->hmask = 0;
    e->cap = 0;
    e->n = 0;
    e->qh = 0;
    e->qt = 0;
    e->qlen = 0;

    if (cap < EP3_CAP_MIN || cap > EP3_CAP_MAX)
        return 0;

    /* 哈希桶数取 >= 2*cap 的最小 2 的幂，负载因子 <= 0.5，
     * 线性探测在逐档容量下都保持期望 O(1)。 */
    int hcap = 16; /* cap 最小 8 时 2*cap=16 */
    while (hcap < cap * 2)
        hcap <<= 1;

    e->tab = (ep3ent_t *)calloc((size_t)cap, sizeof(ep3ent_t));
    e->q = (int *)malloc((size_t)cap * sizeof(int));
    e->hkey = (int *)malloc((size_t)hcap * sizeof(int));
    e->hslot = (int *)malloc((size_t)hcap * sizeof(int));
    if (e->tab == NULL || e->q == NULL || e->hkey == NULL || e->hslot == NULL) {
        free(e->tab);
        free(e->q);
        free(e->hkey);
        free(e->hslot);
        e->tab = NULL;
        e->q = NULL;
        e->hkey = NULL;
        e->hslot = NULL;
        return 0;
    }
    for (int i = 0; i < hcap; i++)
        e->hslot[i] = -1;

    e->hmask = hcap - 1;
    e->cap = cap;
    return 1;
}

void ep3_init(ep3_t *e) {
    /* EP3 来自头文件宏（默认 8），落在合法档位内；若被编译成越界值，
     * init_cap 失败且所有操作对 NULL 表安全返回 0。 */
    (void)ep3_init_cap(e, EP3);
}

void ep3_destroy(ep3_t *e) {
    if (e == NULL)
        return;
    free(e->tab);
    free(e->q);
    free(e->hkey);
    free(e->hslot);
    e->tab = NULL;
    e->q = NULL;
    e->hkey = NULL;
    e->hslot = NULL;
    e->hmask = 0;
    e->cap = 0;
    e->n = 0;
    e->qh = e->qt = e->qlen = 0;
}

int ep3_add(ep3_t *e, int fd, unsigned int events) {
    if (e == NULL || e->tab == NULL)
        return 0;
    if (e->n >= e->cap)
        return 0; /* 容量已满：在册描述符数不得超过容量 */
    if (ep3_hash_lookup(e, fd) >= 0)
        return 0; /* 同一 fd 不重复注册（等价 epoll_ctl EEXIST） */

    int slot = e->n++;
    e->tab[slot].fd = fd;
    e->tab[slot].events = events;
    e->tab[slot].ready = 0; /* 注册时无就绪 */
    ep3_hash_insert(e, fd, slot);
    return 1;
}

int ep3_mark_slot(ep3_t *e, int slot) {
    if (e == NULL || e->tab == NULL)
        return 0;
    if (slot < 0 || slot >= e->n)
        return 0;

    ep3ent_t *en = &e->tab[slot];
    if (en->ready)
        return 1; /* 已有一条未消费就绪：合并，不重复入队 */

    en->ready = 1;
    e->q[e->qt] = slot;
    if (++e->qt == e->cap)
        e->qt = 0;
    e->qlen++;
    return 1;
}

int ep3_mark(ep3_t *e, int fd) {
    if (e == NULL || e->tab == NULL)
        return 0;
    int slot = ep3_hash_lookup(e, fd);
    if (slot < 0)
        return 0; /* 未注册的描述符不能产生派发 */
    return ep3_mark_slot(e, slot);
}

int ep3_ready(ep3_t *e, int *fds, int cap) {
    if (e == NULL || fds == NULL || cap <= 0 || e->tab == NULL)
        return 0;

    int c = 0;
    while (c < cap && e->qlen > 0) {
        int slot = e->q[e->qh];
        if (++e->qh == e->cap)
            e->qh = 0;
        e->qlen--;

        ep3ent_t *en = &e->tab[slot];
        /* 消费点：锁存立即清除。此后直到下一次 ep3_mark，
         * 该描述符不可能再被任何一次 ep3_ready 取出。 */
        en->ready = 0;
        fds[c++] = en->fd;
    }
    return c;
}

int ep3_ready_count(const ep3_t *e) {
    return (e == NULL) ? 0 : e->qlen;
}

int ep3_registered(const ep3_t *e) {
    return (e == NULL) ? 0 : e->n;
}

int ep3_capacity(const ep3_t *e) {
    return (e == NULL) ? 0 : e->cap;
}

int ep3_state(const ep3_t *e, int fd) {
    if (e == NULL || e->tab == NULL)
        return EP3_ST_UNKNOWN;
    int slot = ep3_hash_lookup(e, fd);
    if (slot < 0)
        return EP3_ST_UNKNOWN;
    return e->tab[slot].ready ? EP3_ST_READY : EP3_ST_IDLE;
}

int ep3_snapshot(const ep3_t *e, ep3_status_t *out, int cap) {
    if (e == NULL || e->tab == NULL)
        return 0;
    if (out != NULL && cap > 0) {
        int c = (e->n < cap) ? e->n : cap;
        for (int i = 0; i < c; i++) {
            out[i].fd = e->tab[i].fd;
            out[i].state = e->tab[i].ready ? EP3_ST_READY : EP3_ST_IDLE;
            out[i].events = e->tab[i].events;
        }
    }
    return e->n;
}
