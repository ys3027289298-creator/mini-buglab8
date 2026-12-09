/* 压测：字段数 2..8、写者数 2..16，每档校验
 *  - 读到的 n 个字段必须是同一版本（值全相等，因为每版所有字段写同一个版本号）
 *  - 读到的版本号必须是某写者真实写过的（组合在历史上存在）
 *  - 单写者单读者 100 万次零错误
 *  - 读写耗时抽样 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "seqlock3.h"

static sq3_t s;
static int nfields, nwriters, stop;
static _Atomic long torn, nonexist, reads;

#define WRITES_PER_WRITER 200000

static void *writer(void *p) {
    long me = (long)p;                 /* 版本号按写者分段，便于识别“不存在的组合” */
    long v[SQ3_MAXF];
    for (long i = 1; i <= WRITES_PER_WRITER && !stop; i++) {
        long ver = me * (WRITES_PER_WRITER + 1) + i;
        for (int k = 0; k < nfields; k++) v[k] = ver;
        sq3_writen(&s, v, nfields);
    }
    return 0;
}

static int version_exists(long ver) {
    long me = ver / (WRITES_PER_WRITER + 1);
    long i = ver % (WRITES_PER_WRITER + 1);
    return me >= 0 && me < nwriters && i >= 1 && i <= WRITES_PER_WRITER;
}

static void *reader(void *unused) {
    (void)unused;
    long v[SQ3_MAXF];
    while (!stop) {
        sq3_readn(&s, v, nfields);
        atomic_fetch_add_explicit(&reads, 1, memory_order_relaxed);
        for (int k = 1; k < nfields; k++)
            if (v[k] != v[0]) { atomic_fetch_add(&torn, 1); break; }
        if (v[0] != 0 && !version_exists(v[0])) atomic_fetch_add(&nonexist, 1);
    }
    return 0;
}

static double now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e9 + ts.tv_nsec;
}

int main(void) {
    /* 单写者单读者 100 万次 */
    nfields = 2; nwriters = 1;
    sq3_init(&s);
    for (long i = 1; i <= 1000000; i++) sq3_write(&s, i, i);
    long a, b; int bad1 = 0;
    for (int i = 0; i < 1000000; i++) { sq3_read(&s, &a, &b); if (a != b) bad1++; }
    printf("single writer/reader 1M: bad=%d\n", bad1);

    /* 读写耗时 */
    double t0 = now_ns();
    for (int i = 0; i < 1000000; i++) sq3_write(&s, i, i);
    double wns = (now_ns() - t0) / 1e6;
    t0 = now_ns();
    for (int i = 0; i < 1000000; i++) sq3_read(&s, &a, &b);
    double rns = (now_ns() - t0) / 1e6;
    printf("uncontended: read %.1f ns/op, write %.1f ns/op\n", rns, wns);

    int fails = bad1;
    for (nfields = 2; nfields <= 8; nfields += 2) {
        for (nwriters = 2; nwriters <= 16; nwriters *= 2) {
            sq3_init(&s);
            atomic_store(&torn, 0); atomic_store(&nonexist, 0); atomic_store(&reads, 0);
            stop = 0;
            pthread_t w[16], r;
            pthread_create(&r, 0, reader, 0);
            for (long i = 0; i < nwriters; i++) pthread_create(&w[i], 0, writer, (void *)i);
            for (int i = 0; i < nwriters; i++) pthread_join(w[i], 0);
            stop = 1;
            pthread_join(r, 0);
            long tn = atomic_load(&torn), ne = atomic_load(&nonexist);
            printf("fields=%d writers=%d reads=%ld torn=%ld nonexistent=%ld %s\n",
                   nfields, nwriters, atomic_load(&reads), tn, ne,
                   (tn || ne) ? "FAIL" : "ok");
            fails += (tn != 0) + (ne != 0);
        }
    }
    printf("seqlock3 stress: %s\n", fails ? "FAIL" : "PASS");
    return fails ? 1 : 0;
}
