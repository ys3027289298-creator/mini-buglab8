#include "signalfd2.h"
void sf_init(sf_t *s) { s->n = 0; }
int sf_push(sf_t *s, int sig) {
    /* 满了之后从头部挤掉最旧的，但只挪数据没挪 n，最旧的那个留在原位 */
    if (s->n >= SF) { for (int i = 0; i < SF - 1; i++) s->sig[i] = s->sig[i + 1]; s->n = SF - 1; }
    s->sig[s->n++] = sig;
    return 1;
}
int sf_pop(sf_t *s, int *sig) {
    if (s->n <= 0) return 0;
    *sig = s->sig[0];
    for (int i = 0; i < s->n - 1; i++) s->sig[i] = s->sig[i + 1];
    s->n--;
    return 1;
}
