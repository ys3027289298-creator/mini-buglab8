#include <stdio.h>
#include "epoch.h"
int main(void) {
    ep_t e;
    ep_init(&e);
    ep_enter(&e, 0);
    /* 另外三个线程不在临界区，ep 为零 */
    printf("epoch: min=%u (expect 1, zero should be skipped)\n", ep_min(&e));
    return 0;
}
