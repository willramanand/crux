// Reference twin (not built in CI). Fields: fine. Accessor methods
// (`world.positions_mut()` + `world.velocities()`) fail with E0502, same as Crux natural.cx.
#[derive(Clone, Copy)]
struct Vec2 { x: f32, y: f32 }

const COUNT: usize = 4;

struct World { positions: [Vec2; COUNT], velocities: [Vec2; COUNT] }

fn integrate(positions: &mut [Vec2], velocities: &[Vec2], dt: f32) {
    for (p, v) in positions.iter_mut().zip(velocities) {
        p.x += v.x * dt;
        p.y += v.y * dt;
    }
}

fn main() {
    let mut world = World {
        positions: [Vec2 { x: 0.0, y: 0.0 }; COUNT],
        velocities: [Vec2 { x: 1.0, y: 2.0 }; COUNT],
    };
    integrate(&mut world.positions, &world.velocities, 0.5);
    let p = world.positions[3];
    std::process::exit(if p.x != 0.5 || p.y != 1.0 { 1 } else { 0 });
}
