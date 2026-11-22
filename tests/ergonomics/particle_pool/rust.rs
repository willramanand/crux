// Reference twin (not built in CI). Idiomatic Rust uses `[Option<Particle>; N]` (safe, one tag
// per slot); the MaybeUninit version below mirrors crux.cx and needs the same `unsafe`.
use std::mem::MaybeUninit;

#[derive(Clone, Copy)]
struct Particle { x: f32, life: u32 }

const CAPACITY: usize = 4;

struct Pool { slots: [MaybeUninit<Particle>; CAPACITY], alive: [bool; CAPACITY], count: usize }

impl Pool {
    fn emit(&mut self, x: f32, life: u32) -> bool {
        if let Some(i) = self.alive.iter().position(|a| !a) {
            self.slots[i].write(Particle { x, life });
            self.alive[i] = true;
            self.count += 1;
            return true;
        }
        false
    }
    fn update(&mut self) {
        for i in 0..CAPACITY {
            if !self.alive[i] { continue; }
            // SAFETY: alive[i] means slot i was written by emit and not killed since.
            let p = unsafe { self.slots[i].assume_init_mut() };
            p.x += 1.0;
            p.life -= 1;
            if p.life == 0 { self.alive[i] = false; self.count -= 1; }
        }
    }
}

fn main() {
    let mut pool = Pool { slots: [MaybeUninit::uninit(); CAPACITY], alive: [false; CAPACITY], count: 0 };
    pool.emit(0.0, 1);
    pool.emit(5.0, 3);
    pool.update();
    if pool.count != 1 { std::process::exit(1); }
    pool.emit(9.0, 2);
    pool.update();
    pool.update();
    std::process::exit(if pool.count == 0 { 0 } else { 2 });
}
