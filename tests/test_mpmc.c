#include <stdio.h>
#include "mpmc.h"
int main(void) {
    static mpmc_t q;
    mpmc_init(&q);
    int ok = 0;
    for (int i = 0; i < 20; i++) ok += mpmc_push(&q, i);
    printf("mpmc: pushed=%d cap=%d\n", ok, MC);
    int v = 0;
    printf("mpmc: pop=%d v=%d\n", mpmc_pop(&q, &v), v);
    return 0;
}
