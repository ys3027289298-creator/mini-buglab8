#include <stdio.h>
#include "rwspin.h"
int main(void) {
    rws_t l;
    rws_init(&l);
    printf("rwspin: rlock=%d r=%d\n", rws_rlock(&l), l.r);
    for (int i = 0; i < 5; i++) rws_rlock(&l);
    printf("rwspin: r=%d wlock=%d (writer starves)\n", l.r, rws_wlock(&l));
    return 0;
}
