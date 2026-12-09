#include <stddef.h>
/* 危险指针：读之前先发布指针，回收时检查。 */
#define HZ 8
typedef struct { void *ptr[HZ]; int n; } hz_t;
void hz_init(hz_t *h);
int  hz_set(hz_t *h, void *p);
void hz_clear(hz_t *h, int slot);
int  hz_busy(const hz_t *h, void *p);
