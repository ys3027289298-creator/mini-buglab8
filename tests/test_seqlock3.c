#include <stdio.h>
#include "seqlock3.h"
int main(void) {
    sq3_t s;
    sq3_init(&s);
    sq3_write(&s, 1, 2);
    long a = 0, b = 0;
    printf("seqlock3: after write seq=%u (odd means writer still inside)\n", s.seq);
    printf("seqlock3: read ok=%d a=%ld b=%ld\n", sq3_read(&s, &a, &b), a, b);
    return 0;
}
