#include <stdio.h>
#include "threadpool2.h"

/* 仓库自带冒烟驱动：4 个线程、默认队列。
 * 10 次提交 = 4 次直接派发（idle 4->0）+ 6 次入队（queued=6）；
 * 10 次完成把全部任务做完后，idle 必须回到 4、queued 回到 0。 */
int main(void) {
    tp2_t t;
    tp2_init(&t, 4);

    for (int i = 0; i < 10; i++) {
        if (tp2_submit(&t) != 1) {
            printf("threadpool2: unexpected reject at submit %d\n", i);
            return 1;
        }
    }
    if (tp2_idle(&t) != 0 || tp2_queued(&t) != 6) {
        printf("threadpool2: after 10 submits idle=%d queued=%d "
               "(expect idle=0 queued=6)\n", tp2_idle(&t), tp2_queued(&t));
        return 1;
    }

    for (int i = 0; i < 10; i++) tp2_complete(&t);

    if (tp2_idle(&t) != 4 || tp2_queued(&t) != 0 ||
        tp2_completed(&t) != 10 || tp2_rejected(&t) != 0) {
        printf("threadpool2: after drain idle=%d queued=%d completed=%lld "
               "rejected=%lld (expect 4/0/10/0)\n",
               tp2_idle(&t), tp2_queued(&t),
               tp2_completed(&t), tp2_rejected(&t));
        return 1;
    }

    /* qcap=0：idle 归零后新任务必须被拒，完成后名额恢复。 */
    tp2_t z;
    tp2_init_cap(&z, 4, 0);
    for (int i = 0; i < 4; i++) tp2_submit(&z);
    if (tp2_submit(&z) != 0 || tp2_idle(&z) != 0) {
        printf("threadpool2: qcap=0 boundary wrong: idle=%d queued=%d\n",
               tp2_idle(&z), tp2_queued(&z));
        return 1;
    }
    tp2_complete(&z);
    if (tp2_idle(&z) != 1 || tp2_submit(&z) != 1 || tp2_idle(&z) != 0) {
        printf("threadpool2: recovery after complete wrong: idle=%d\n",
               tp2_idle(&z));
        return 1;
    }

    printf("threadpool2: OK idle=4 queued=0 accepted=%lld completed=%lld "
           "rejected=%lld\n",
           tp2_accepted(&t), tp2_completed(&t), tp2_rejected(&t));
    return 0;
}
