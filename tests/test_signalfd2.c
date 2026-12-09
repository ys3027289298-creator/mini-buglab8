#include <stdio.h>
#include "signalfd2.h"
int main(void) {
    sf_t s;
    sf_init(&s);
    for (int i = 1; i <= 12; i++) sf_push(&s, i);
    int v = 0;
    sf_pop(&s, &v);
    printf("signalfd2: after pushing 1..12 (cap 8), first pop=%d (expect 5)\n", v);
    return 0;
}
