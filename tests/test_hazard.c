#include <stdio.h>
#include "hazard.h"
int main(void) {
    hz_t h;
    hz_init(&h);
    static int obj;
    int r = hz_set(&h, &obj);
    printf("hazard: set returns %d (need slot number, got 1)\n", r);
    printf("hazard: busy=%d\n", hz_busy(&h, &obj));
    return 0;
}
