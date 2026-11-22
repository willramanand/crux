// Reference twin (not built in CI). Rust needs a lifetime parameter on the context struct;
// Crux's `ref struct` (natural.cx) would not. Reading `world.events` between two passes while
// `ctx` is still used later is E0502 in Rust as well (one struct value keeps all its loans).
#[derive(Clone, Copy)]
struct Vec2 { x: f32, y: f32 }

struct World { positions: [Vec2; 3], velocities: [Vec2; 3], events: Vec<u32> }

struct Ctx<'a> { positions: &'a mut [Vec2], velocities: &'a [Vec2], events: &'a mut Vec<u32> }

impl World {
    fn ctx(&mut self) -> Ctx<'_> {
        Ctx { positions: &mut self.positions, velocities: &self.velocities, events: &mut self.events }
    }
}

fn movement(ctx: &mut Ctx) {
    for i in 0..ctx.positions.len() {
        ctx.positions[i].x += ctx.velocities[i].x;
        if ctx.positions[i].x > 1.5 { ctx.events.push(1); }
    }
}

fn main() {
    let mut world = World {
        positions: [Vec2 { x: 0.0, y: 0.0 }; 3],
        velocities: [Vec2 { x: 1.0, y: 0.0 }; 3],
        events: Vec::new(),
    };
    let mut ctx = world.ctx();
    movement(&mut ctx);
    movement(&mut ctx);
    let _ = world.positions[0].y;
    let ok = world.events.len() == 3 && world.positions[0].x == 2.0;
    std::process::exit(if ok { 0 } else { 1 });
}
