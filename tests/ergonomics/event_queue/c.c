/* Reference twin. `world_emit(world, ..)` while holding `body` is fine in C. */
#include <stddef.h>
#include <stdint.h>

#define BODIES 2
#define EVENTS 8

typedef struct { float y, vy; } Body;
typedef struct { uint32_t kind, body; } Event;
typedef struct { Event items[EVENTS]; size_t len; } Queue;
typedef struct { Body bodies[BODIES]; Queue events; } World;

static void queue_push(Queue *q, Event e) {
    if (q->len < EVENTS) q->items[q->len++] = e;
}

static void world_emit(World *w, Event e) { queue_push(&w->events, e); }

static void physics(World *world) {
    for (size_t i = 0; i < BODIES; i++) {
        Body *body = &world->bodies[i];
        body->y += body->vy;
        if (body->y < 0.0f) {
            world_emit(world, (Event){1, (uint32_t)i});
            body->y = 0.0f;
        }
    }
}

static void ai(const Body *bodies, size_t n, Queue *events) {
    for (size_t i = 0; i < n; i++)
        if (bodies[i].y == 0.0f) queue_push(events, (Event){2, (uint32_t)i});
}

int main(void) {
    World world = {{{0.5f, -1.0f}, {0.5f, -1.0f}}, {{{0, 0}}, 0}};
    physics(&world);
    ai(world.bodies, BODIES, &world.events);
    return (world.events.len != 4 || world.events.items[2].kind != 2) ? 1 : 0;
}
