#include <stdio.h>
#include "epoll3.h"
int main(void) {
    ep3_t e;
    ep3_init(&e);
    ep3_add(&e, 3, 1u);
    int fds[4];
    printf("epoll3: round1 ready=%d\n", ep3_ready(&e, fds, 4));
    printf("epoll3: round2 ready=%d (expect 0, no new events)\n", ep3_ready(&e, fds, 4));
    return 0;
}
