/* Reference twin. Uninitialized slots are just memory; reading a dead slot is silent. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CAPACITY 4

typedef struct { float x; uint32_t life; } Particle;
typedef struct { Particle slots[CAPACITY]; bool alive[CAPACITY]; size_t count; } Pool;

static bool pool_emit(Pool *p, float x, uint32_t life) {
    for (size_t i = 0; i < CAPACITY; i++) {
        if (!p->alive[i]) {
            p->slots[i] = (Particle){x, life};
            p->alive[i] = true;
            p->count++;
            return true;
        }
    }
    return false;
}

static void pool_update(Pool *p) {
    for (size_t i = 0; i < CAPACITY; i++) {
        if (!p->alive[i]) continue;
        Particle *q = &p->slots[i];
        q->x += 1.0f;
        if (--q->life == 0) { p->alive[i] = false; p->count--; }
    }
}

int main(void) {
    Pool pool;
    for (size_t i = 0; i < CAPACITY; i++) pool.alive[i] = false;
    pool.count = 0;
    pool_emit(&pool, 0.0f, 1);
    pool_emit(&pool, 5.0f, 3);
    pool_update(&pool);
    if (pool.count != 1) return 1;
    pool_emit(&pool, 9.0f, 2);
    pool_update(&pool);
    pool_update(&pool);
    return pool.count != 0 ? 2 : 0;
}
