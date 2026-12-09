#include <stdio.h>
#include "condvar2.h"
int main(void) {
    cv2_t c;
    cv2_init(&c);
    cv2_wait(&c);
    cv2_signal(&c);
    cv2_wait(&c);
    printf("condvar2: waiters=%d (expect 0 after both woke)\n", c.waiters);
    return 0;
}
