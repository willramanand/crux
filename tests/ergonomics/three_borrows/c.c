/* Reference twin. A context struct of three pointers; no tracking at all. */
#include <stddef.h>
#include <stdint.h>

#define COUNT 3
#define EVENTS 8

typedef struct { float x, y; } Vec2;
typedef struct { uint32_t kinds[EVENTS]; size_t len; } Queue;
typedef struct { Vec2 positions[COUNT]; Vec2 velocities[COUNT]; Queue events; } World;
typedef struct { Vec2 *positions; const Vec2 *velocities; Queue *events; } Ctx;

static void queue_push(Queue *q, uint32_t kind) {
    if (q->len < EVENTS) q->kinds[q->len++] = kind;
}

static void movement(Ctx *ctx) {
    for (size_t i = 0; i < COUNT; i++) {
        ctx->positions[i].x += ctx->velocities[i].x;
        if (ctx->positions[i].x > 1.5f) queue_push(ctx->events, 1);
    }
}

int main(void) {
    World world = {{{0}}, {{1.0f, 0.0f}, {1.0f, 0.0f}, {1.0f, 0.0f}}, {{0}, 0}};
    Ctx ctx = {world.positions, world.velocities, &world.events};
    movement(&ctx);
    size_t seen = world.events.len;
    movement(&ctx);
    return (seen != 0 || world.events.len != 3 || world.positions[0].x != 2.0f) ? 1 : 0;
}
