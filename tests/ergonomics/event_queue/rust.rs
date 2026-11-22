// Reference twin (not built in CI). `world.emit(..)` while `body` is live is E0499 in Rust too;
// same workaround: push through the disjoint `events` field.
#[derive(Clone, Copy)]
struct Body { y: f32, vy: f32 }

#[derive(Clone, Copy)]
struct Event { kind: u32, body: u32 }

struct World { bodies: [Body; 2], events: Vec<Event> }

fn physics(world: &mut World) {
    for (i, body) in world.bodies.iter_mut().enumerate() {
        body.y += body.vy;
        if body.y < 0.0 {
            world.events.push(Event { kind: 1, body: i as u32 });
            body.y = 0.0;
        }
    }
}

fn ai(bodies: &[Body], events: &mut Vec<Event>) {
    for (i, b) in bodies.iter().enumerate() {
        if b.y == 0.0 { events.push(Event { kind: 2, body: i as u32 }); }
    }
}

fn main() {
    let mut world = World { bodies: [Body { y: 0.5, vy: -1.0 }; 2], events: Vec::new() };
    physics(&mut world);
    ai(&world.bodies, &mut world.events);
    let _ = world.events[0].body;
    std::process::exit(if world.events.len() == 4 && world.events[2].kind == 2 { 0 } else { 1 });
}
