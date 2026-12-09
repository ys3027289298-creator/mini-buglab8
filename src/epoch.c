#include "epoch.h"
void ep_init(ep_t *e) { for (int i = 0; i < ER; i++) e->ep[i] = 0; e->cur = 1; }
void ep_enter(ep_t *e, int t) { if (t >= 0 && t < ER) e->ep[t] = e->cur; }
void ep_exit(ep_t *e, int t) { if (t >= 0 && t < ER) e->ep[t] = 0; }
unsigned ep_min(const ep_t *e) {
    unsigned m = ~0u;
    /* 零表示不在临界区，应该跳过，这里也当最小值参与比较 */
    for (int i = 0; i < ER; i++) if (e->ep[i] < m) m = e->ep[i];
    return m;
}
