// Reference twin (not built in CI). `step(&b[cur], &mut b[1 - cur])` is E0502 in Rust too.
// Idiomatic Rust keeps two fields and `std::mem::swap`s them after each step.
#[derive(Clone, Copy)]
struct State { cells: [i32; 4] }

fn step(prev: &State, next: &mut State) {
    for i in 0..prev.cells.len() { next.cells[i] = prev.cells[i] + 1; }
}

struct Buffers { current: State, next: State }

impl Buffers {
    fn advance(&mut self) {
        step(&self.current, &mut self.next);
        std::mem::swap(&mut self.current, &mut self.next);
    }
}

fn main() {
    let mut b = Buffers { current: State { cells: [0; 4] }, next: State { cells: [0; 4] } };
    for _ in 0..3 { b.advance(); }
    std::process::exit(if b.current.cells[0] == 3 { 0 } else { 1 });
}
