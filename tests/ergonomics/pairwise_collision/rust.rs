// Reference twin (not built in CI). `resolve(&mut b[i], &mut b[j])` is E0499 in Rust too;
// the idiomatic split is `split_at_mut` (std), which Crux lacks today (GE.1).
#[derive(Clone, Copy)]
struct Body { x: f32, vx: f32 }

fn resolve(a: &mut Body, b: &mut Body) {
    std::mem::swap(&mut a.vx, &mut b.vx);
}

fn main() {
    let mut bodies = [Body { x: 0.0, vx: 1.0 }; 3];
    bodies[1].vx = -1.0;
    for i in 0..bodies.len() {
        for j in i + 1..bodies.len() {
            let (head, tail) = bodies.split_at_mut(j);
            resolve(&mut head[i], &mut tail[0]);
        }
    }
    let _ = bodies[0].x;
    let ok = bodies[0].vx == 1.0 && bodies[1].vx == -1.0 && bodies[2].vx == 1.0;
    std::process::exit(if ok { 0 } else { 1 });
}
