/* Reference twin. A system may register or clear systems while the table is iterated. */
#include <stddef.h>

#define MAX_SYSTEMS 4

typedef struct World World;
typedef void (*System)(World *);
struct World { System systems[MAX_SYSTEMS]; size_t count; int score; };

static void add_one(World *w) { w->score += 1; }
static void twice(World *w) { w->score *= 2; }

static void world_register(World *w, System s) { w->systems[w->count++] = s; }

static void world_run(World *w) {
    for (size_t i = 0; i < w->count; i++) w->systems[i](w);
}

int main(void) {
    World world = {{0}, 0, 1};
    world_register(&world, add_one);
    world_register(&world, twice);
    world_run(&world);
    return world.score != 4 ? 1 : 0;
}
