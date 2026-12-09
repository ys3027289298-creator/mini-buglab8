#include <stdio.h>
#include "barrier3.h"
int main(void) {
    bar3_t b;
    bar3_init(&b, 3);
    int r1 = 0, r2 = 0;
    for (int i = 0; i < 3; i++) r1 += bar3_wait(&b);
    for (int i = 0; i < 3; i++) r2 += bar3_wait(&b);
    printf("barrier3: gen1 pass=%d gen2 pass=%d gen=%d (each round 1)\n", r1, r2, bar3_gen(&b));
    return 0;
}
