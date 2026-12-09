#include <stdio.h>
#include "sema2.h"
int main(void) {
    sem2_t s;
    sem2_init(&s, 1);
    printf("sema2: wait1=%d v=%d\n", sem2_wait(&s), sem2_value(&s));
    printf("sema2: wait2=%d v=%d (expect block, v=0)\n", sem2_wait(&s), sem2_value(&s));
    return 0;
}
