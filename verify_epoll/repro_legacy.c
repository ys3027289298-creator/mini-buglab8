/*
 * repro_legacy.c —— 只用旧版 epoll3 的三个接口复现报告场景。
 *
 * 同一份源码分别对照编译：
 *   - 基线 2341384 的 include/epoll3.h + src/epoll3.c：
 *     ep3_add() 把 ready 置 1、ep3_ready() 不清锁存 -> first=1 second=1；
 *   - 修复后的 epoll3：注册不再自带就绪 -> add 后两次取都是 0；
 *     “一次就绪只派发一次”的完整路径由 accept_epoll.c 的 G1 用
 *     ep3_mark() 显式驱动验证。
 *
 * 本程序是对照演示器，始终以 0 退出；是否复现缺陷看输出行。
 */
#include <stdio.h>
#include "epoll3.h"

int main(void) {
    ep3_t e;
    ep3_init(&e);
    ep3_add(&e, 3, 1u); /* 旧实现：这一步同时把 ready 置 1 */

    int fds[4];
    int r1 = ep3_ready(&e, fds, 4);
    int r2 = ep3_ready(&e, fds, 4);

    printf("repro_legacy: first_ready=%d(fd=%d) second_ready=%d(fd=%d)\n",
           r1, r1 > 0 ? fds[0] : -1, r2, r2 > 0 ? fds[0] : -1);
    if (r1 == 1 && r2 == 1)
        printf("repro_legacy: 基线缺陷复现——同一描述符被重复派发\n");
    else if (r1 == 0 && r2 == 0)
        printf("repro_legacy: 修复语义——注册不自带就绪，就绪需 ep3_mark；"
               "重复派发路径已消除\n");
    else
        printf("repro_legacy: 意外输出\n");
    return 0;
}
