/* Reference twin. Returned pointer dangles if a later load reallocates (here: fixed slots). */
#include <stddef.h>
#include <stdint.h>

#define SLOTS 4

typedef struct { uint32_t id, width; } Texture;
typedef struct { Texture textures[SLOTS]; size_t len; } Cache;

static Texture *cache_find(Cache *c, uint32_t id) {
    for (size_t i = 0; i < c->len; i++)
        if (c->textures[i].id == id) return &c->textures[i];
    return NULL;
}

static Texture *cache_get_or_load(Cache *c, uint32_t id) {
    Texture *found = cache_find(c, id);
    if (found) return found;
    size_t slot = c->len % SLOTS;
    c->textures[slot] = (Texture){id, id * 16};
    if (c->len < SLOTS) c->len++;
    return &c->textures[slot];
}

int main(void) {
    Cache cache = {{{0, 0}}, 0};
    cache_get_or_load(&cache, 3)->width += 1;
    cache_get_or_load(&cache, 5);
    return (cache_get_or_load(&cache, 3)->width != 49 || cache.len != 2) ? 1 : 0;
}
