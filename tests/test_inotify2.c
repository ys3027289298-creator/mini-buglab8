#include <stdio.h>
#include <string.h>
#include "inotify2.h"
int main(void) {
    static in2tab_t t;
    in2_init(&t);
    in2_add(&t, "/tmp/a", 1u);
    printf("inotify2: match /tmp/a -> %d\n", in2_match(&t, "/tmp/a"));
    char p[80];
    memset(p, 'p', 79); p[79] = 0;
    printf("inotify2: long path add=%d\n", in2_add(&t, p, 2u));
    return 0;
}
