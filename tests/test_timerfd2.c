#include <stdio.h>
#include "timerfd2.h"
int main(void) {
    tf2_t t;
    tf2_init(&t, 10);
    tf2_arm(&t, 100);
    printf("timerfd2: at now=100 expires=%ld (expect 1)\n", tf2_expire(&t, 100));
    printf("timerfd2: at now=120 expires=%ld\n", tf2_expire(&t, 120));
    return 0;
}
