// R5.10b bench twin (Rust): same rows, keys and op counts as ../crux/main.cx.
// `map_twin std` = std HashMap / HashSet (SipHash-1-3), `map_twin hashbrown` = hashbrown 0.15
// with foldhash. Prints `<row> <n> <ns per op>`.
use std::hint::black_box;
use std::time::Instant;

fn key(i: u64) -> u64 {
    i.wrapping_mul(0x9E37_79B9_7F4A_7C15)
}

fn report(row: &str, n: u64, ns: u128, ops: u64) {
    let ps = ns * 1000 / ops as u128;
    println!("{} {} {}.{}", row, n, ps / 1000, ps % 1000 / 100);
}

macro_rules! bench {
    ($map:ty, $set:ty, $n:expr, $acc:expr) => {{
        let n: u64 = $n;
        let rounds = (4_000_000 / n).max(1);
        let ops = rounds * n;
        let t = Instant::now();
        for _ in 0..rounds {
            let mut m = <$map>::default();
            for i in 0..n {
                black_box(m.insert(key(i), i));
            }
            $acc = $acc.wrapping_add(m.len() as u64);
        }
        report("map_insert", n, t.elapsed().as_nanos(), ops);
        let mut m = <$map>::default();
        for i in 0..n {
            m.insert(key(i), i);
        }
        let t = Instant::now();
        for _ in 0..rounds {
            for i in 0..n {
                if let Some(v) = m.get(&key(i)) {
                    $acc = $acc.wrapping_add(*v);
                }
            }
        }
        report("map_get_hit", n, t.elapsed().as_nanos(), ops);
        let t = Instant::now();
        for _ in 0..rounds {
            for i in 0..n {
                if m.contains_key(&key(i + n)) {
                    $acc = $acc.wrapping_add(1);
                }
            }
        }
        report("map_get_miss", n, t.elapsed().as_nanos(), ops);
        let t = Instant::now();
        for _ in 0..rounds {
            for i in 0..n {
                if let Some(v) = m.remove(&key(i)) {
                    $acc = $acc.wrapping_add(v);
                }
            }
            for i in 0..n {
                black_box(m.insert(key(i), i));
            }
        }
        report("map_remove_insert", n, t.elapsed().as_nanos(), ops);
        let t = Instant::now();
        for _ in 0..rounds {
            let mut s = <$set>::default();
            for i in 0..n {
                black_box(s.insert(key(i)));
            }
            $acc = $acc.wrapping_add(s.len() as u64);
        }
        report("set_insert", n, t.elapsed().as_nanos(), ops);
        let mut s = <$set>::default();
        for i in 0..n {
            s.insert(key(i));
        }
        let t = Instant::now();
        for _ in 0..rounds {
            for i in 0..n {
                if s.contains(&key(i)) {
                    $acc = $acc.wrapping_add(1);
                }
            }
        }
        report("set_contains", n, t.elapsed().as_nanos(), ops);
    }};
}

fn main() {
    let which = std::env::args().nth(1).unwrap_or_else(|| "std".to_string());
    let mut acc: u64 = 0;
    for &n in &[8u64, 64, 1000, 100_000, 1_000_000] {
        if which == "hashbrown" {
            bench!(hashbrown::HashMap<u64, u64>, hashbrown::HashSet<u64>, n, acc);
        } else {
            bench!(std::collections::HashMap<u64, u64>, std::collections::HashSet<u64>, n, acc);
        }
    }
    println!("checksum {}", acc);
}
