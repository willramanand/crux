/* Reference twin. */
#include <stdint.h>

typedef struct { float move_x, zoom; } Input;
typedef struct { float x, scale; } Camera;
typedef struct { uint32_t draws; float last_x; } Frame;
typedef struct { Input input; Camera camera; Frame frame; } Game;

static void poll_input(Input *input, uint32_t tick) { input->move_x = (float)tick; input->zoom = 2.0f; }
static void update_camera(Camera *c, const Input *in) { c->x += in->move_x; c->scale = in->zoom; }
static void render(Frame *f, const Camera *c) { f->draws++; f->last_x = c->x * c->scale; }

static void game_tick(Game *g, uint32_t tick) {
    poll_input(&g->input, tick);
    update_camera(&g->camera, &g->input);
    render(&g->frame, &g->camera);
}

int main(void) {
    Game game = {{0.0f, 1.0f}, {0.0f, 1.0f}, {0, 0.0f}};
    for (uint32_t tick = 1; tick <= 3; tick++) game_tick(&game, tick);
    return (game.frame.draws != 3 || game.frame.last_x != 12.0f) ? 1 : 0;
}
