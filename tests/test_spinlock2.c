#include <stdio.h>
#include "spinlock2.h"
int main(void) {
    spin2_t s;
    spin2_init(&s);
    s.lock = 2;   /* 被置成二 */
    printf("spinlock2: trylock on lock=2 -> %d (expect 0)\n", spin2_trylock(&s));
    printf("spinlock2: lock=2 would spin forever because loop tests ==1\n");
    return 0;
}
