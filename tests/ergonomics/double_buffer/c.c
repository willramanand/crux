/* Reference twin. Index flip; nothing stops cur == next. */
#include <stddef.h>

#define CELLS 4

typedef struct { int cells[CELLS]; } State;

static void step(const State *prev, State *next) {
    for (size_t i = 0; i < CELLS; i++) next->cells[i] = prev->cells[i] + 1;
}

int main(void) {
    State buffers[2] = {{{0}}, {{0}}};
    size_t current = 0;
    for (int frame = 0; frame < 3; frame++) {
        step(&buffers[current], &buffers[1 - current]);
        current = 1 - current;
    }
    return buffers[current].cells[0] != 3 ? 1 : 0;
}
