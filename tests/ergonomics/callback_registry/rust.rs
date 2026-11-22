// Reference twin (not built in CI). Function pointers are `Copy`, so copying the entry out
// before the call is accepted; `(self.systems[i])(self)` is E0502 in Rust.
struct World { systems: Vec<fn(&mut World)>, score: i32 }

fn add_one(world: &mut World) { world.score += 1; }
fn double(world: &mut World) { world.score *= 2; }

impl World {
    fn register(&mut self, system: fn(&mut World)) { self.systems.push(system); }
    fn run(&mut self) {
        for i in 0..self.systems.len() {
            let system = self.systems[i];
            system(self);
        }
    }
}

fn main() {
    let mut world = World { systems: Vec::new(), score: 1 };
    world.register(add_one);
    world.register(double);
    world.run();
    std::process::exit(if world.score == 4 { 0 } else { 1 });
}
