/* Reference twin. No borrow rules: any accessor shape works, nothing checks aliasing. */
#include <stddef.h>

#define COUNT 4

typedef struct { float x, y; } Vec2;
typedef struct { Vec2 positions[COUNT]; Vec2 velocities[COUNT]; } World;

static void integrate(Vec2 *positions, const Vec2 *velocities, size_t n, float dt) {
    for (size_t i = 0; i < n; i++) {
        positions[i].x += velocities[i].x * dt;
        positions[i].y += velocities[i].y * dt;
    }
}

int main(void) {
    World world;
    for (size_t i = 0; i < COUNT; i++) {
        world.positions[i] = (Vec2){0.0f, 0.0f};
        world.velocities[i] = (Vec2){1.0f, 2.0f};
    }
    integrate(world.positions, world.velocities, COUNT, 0.5f);
    Vec2 p = world.positions[3];
    return (p.x != 0.5f || p.y != 1.0f) ? 1 : 0;
}
