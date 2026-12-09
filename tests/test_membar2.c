#include <stdio.h>
#include "membar2.h"
int main(void) {
    mb2_t m = {0, 0};
    int a = 0, b = 0;
    printf("mem bar2: consume before produce=%d\n", mb2_consume(&m, &a, &b));
    mb2_produce(&m, 1, 2);
    printf("mem bar2: consume after produce=%d a=%d b=%d\n", mb2_consume(&m, &a, &b), a, b);
    return 0;
}
