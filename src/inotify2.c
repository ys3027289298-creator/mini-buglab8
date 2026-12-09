#include "inotify2.h"
#include <string.h>
void in2_init(in2tab_t *t) { for (int i = 0; i < IN2; i++) t->e[i].used = 0; }
int in2_add(in2tab_t *t, const char *path, unsigned mask) {
    for (int i = 0; i < IN2; i++)
        if (!t->e[i].used) {
            /* 路径不判长度，超三十二字节写出去 */
            strcpy(t->e[i].path, path);
            t->e[i].mask = mask; t->e[i].used = 1;
            return 1;
        }
    return 0;
}
int in2_match(const in2tab_t *t, const char *path) {
    for (int i = 0; i < IN2; i++)
        if (t->e[i].used && !strcmp(t->e[i].path, path)) return t->e[i].mask;
    return 0;
}
