/* Reference twin. Two pointers into one array; i == j aliasing is the caller's problem. */
#include <stddef.h>

typedef struct { float x, vx; } Body;

static void resolve(Body *a, Body *b) {
    float t = a->vx;
    a->vx = b->vx;
    b->vx = t;
}

int main(void) {
    Body bodies[3] = {{0.0f, 1.0f}, {0.0f, -1.0f}, {0.0f, 1.0f}};
    for (size_t i = 0; i < 3; i++)
        for (size_t j = i + 1; j < 3; j++)
            resolve(&bodies[i], &bodies[j]);
    return (bodies[0].vx != 1.0f || bodies[1].vx != -1.0f || bodies[2].vx != 1.0f) ? 1 : 0;
}
