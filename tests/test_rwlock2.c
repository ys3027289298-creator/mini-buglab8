#include <stdio.h>
#include "rwlock2.h"
int main(void) {
    rw2_t l;
    rw2_init(&l);
    rw2_rlock(&l);
    int w = rw2_wlock(&l);
    printf("rwlock2: writer acquired while %d readers held -> %d (expect 0)\n", l.readers, w);
    printf("rwlock2: readers=%d writer=%d\n", l.readers, l.writer);
    return 0;
}
