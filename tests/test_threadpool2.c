#include <stdio.h>
#include "threadpool2.h"
int main(void) {
    tp2_t t;
    tp2_init(&t, 4);
    for (int i = 0; i < 10; i++) tp2_submit(&t);
    printf("threadpool2: idle=%d queued=%d total=4 (expect idle >= 0)\n", tp2_idle(&t), tp2_queued(&t));
    return 0;
}
