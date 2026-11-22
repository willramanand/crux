// Reference twin (not built in CI). Same shape; Rust also proves the field borrows disjoint.
struct Input { move_x: f32, zoom: f32 }
struct Camera { x: f32, scale: f32 }
struct Frame { draws: u32, last_x: f32 }
struct Game { input: Input, camera: Camera, frame: Frame }

fn poll(input: &mut Input, tick: u32) { input.move_x = tick as f32; input.zoom = 2.0; }
fn update_camera(camera: &mut Camera, input: &Input) { camera.x += input.move_x; camera.scale = input.zoom; }
fn render(frame: &mut Frame, camera: &Camera) { frame.draws += 1; frame.last_x = camera.x * camera.scale; }

impl Game {
    fn tick(&mut self, tick: u32) {
        poll(&mut self.input, tick);
        update_camera(&mut self.camera, &self.input);
        render(&mut self.frame, &self.camera);
    }
}

fn main() {
    let mut game = Game {
        input: Input { move_x: 0.0, zoom: 1.0 },
        camera: Camera { x: 0.0, scale: 1.0 },
        frame: Frame { draws: 0, last_x: 0.0 },
    };
    for tick in 1..=3 { game.tick(tick); }
    std::process::exit(if game.frame.draws == 3 && game.frame.last_x == 12.0 { 0 } else { 1 });
}
