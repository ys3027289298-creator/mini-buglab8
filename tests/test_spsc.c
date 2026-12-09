#include <stdio.h>
#include "spsc.h"
int main(void) {
    static spsc_t q;
    spsc_init(&q);
    int ok = 0;
    for (int i = 0; i < 20; i++) ok += spsc_push(&q, i);
    printf("spsc: cap=%d pushed ok=%d (should refuse after 8)\n", SC, ok);
    int v = 0;
    spsc_pop(&q, &v);
    printf("spsc: first pop=%d (expect 12, 0..11 overwritten)\n", v);
    return 0;
}
