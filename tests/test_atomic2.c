#include <stdio.h>
#include "atomic2.h"
int main(void) {
    at2_t a;
    at2_init(&a);
    printf("atomic2: add 5 old=%ld now=%ld\n", at2_add(&a, 5), at2_get(&a));
    printf("atomic2: cas 5->9 = %ld now=%ld\n", at2_cas(&a, 5, 9), at2_get(&a));
    return 0;
}
