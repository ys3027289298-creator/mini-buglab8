#include <stdio.h>
#include "eventfd2.h"
int main(void) {
    ev2_t e;
    ev2_init(&e, 10);
    ev2_write(&e, 8);
    ev2_write(&e, 8);
    printf("eventfd2: wrote 8+8 max 10 -> v=%llu (expect <= 10)\n", e.v);
    return 0;
}
