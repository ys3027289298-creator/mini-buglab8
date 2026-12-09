#include <stdio.h>
#include "futex3.h"
int main(void) {
    fx3_t f;
    fx3_init(&f);
    f.word = 5;
    printf("futex3: wait with expect=0 when word=5 -> %d (expect 1, do not wait)\n", fx3_wait(&f, 0));
    printf("futex3: waiters=%d\n", fx3_waiters(&f));
    return 0;
}
