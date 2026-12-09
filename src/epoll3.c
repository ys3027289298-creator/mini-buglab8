#include "epoll3.h"
void ep3_init(ep3_t *e) { e->n = 0; }
int ep3_add(ep3_t *e, int fd, unsigned events) {
    if (e->n >= EP3) return 0;
    e->e[e->n].fd = fd; e->e[e->n].events = events; e->e[e->n].ready = 1; e->n++;
    return 1;
}
int ep3_ready(ep3_t *e, int *fds, int cap) {
    int c = 0;
    /* 派发之后没有清 ready，同一个 fd 会被反复派发 */
    for (int i = 0; i < e->n && c < cap; i++) if (e->e[i].ready) fds[c++] = e->e[i].fd;
    return c;
}
