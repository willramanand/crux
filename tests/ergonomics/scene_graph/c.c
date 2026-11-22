/* Reference twin. Same generational slots; nothing stops a caller indexing a stale slot. */
#include <stdbool.h>
#include <stdint.h>

#define CAPACITY 8

typedef struct { uint32_t index, generation; } NodeHandle;
typedef struct { bool has_parent; NodeHandle parent; float local_x, world_x; } Node;
typedef struct { Node nodes[CAPACITY]; uint32_t generations[CAPACITY]; bool used[CAPACITY]; } NodeStore;

static bool store_insert(NodeStore *s, Node node, NodeHandle *out) {
    for (uint32_t i = 0; i < CAPACITY; i++) {
        if (!s->used[i]) {
            s->used[i] = true;
            s->nodes[i] = node;
            *out = (NodeHandle){i, s->generations[i]};
            return true;
        }
    }
    return false;
}

static bool store_valid(const NodeStore *s, NodeHandle h) {
    return h.index < CAPACITY && s->used[h.index] && s->generations[h.index] == h.generation;
}

static void store_remove(NodeStore *s, NodeHandle h) {
    if (store_valid(s, h)) {
        s->used[h.index] = false;
        s->generations[h.index]++;
    }
}

static void store_update(NodeStore *s) {
    for (uint32_t i = 0; i < CAPACITY; i++) {
        if (!s->used[i]) continue;
        float base = 0.0f;
        if (s->nodes[i].has_parent && store_valid(s, s->nodes[i].parent))
            base = s->nodes[s->nodes[i].parent.index].world_x;
        s->nodes[i].world_x = base + s->nodes[i].local_x;
    }
}

int main(void) {
    static NodeStore store;
    NodeHandle root = {0, 0}, child = {0, 0};
    store_insert(&store, (Node){false, {0, 0}, 1.0f, 0.0f}, &root);
    store_insert(&store, (Node){true, root, 2.0f, 0.0f}, &child);
    store_update(&store);
    if (store.nodes[child.index].world_x != 3.0f) return 1;
    store_remove(&store, child);
    return store_valid(&store, child) ? 2 : 0;
}
