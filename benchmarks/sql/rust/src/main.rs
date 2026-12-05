//! rusqlite (bundled SQLite) twin of ../../crux/main.cx: same CLI, SQL, PRAGMAs, data and
//! `ok workload=.. ops=.. ns=.. check=..` output line (see that file's header).

use rusqlite::{params, Connection, OpenFlags};
use std::process::ExitCode;
use std::time::Instant;

struct Rec {
    id: i64,
    i: i64,
    s: String,
    r: f64,
    b: Vec<u8>,
}

struct Data {
    texts: Vec<String>,
    blobs: Vec<Vec<u8>>,
}

fn make_data() -> Data {
    let texts = (0..16)
        .map(|k| format!("sqlbench-text-payload-{k:02}"))
        .collect();
    let blobs = (0..16usize)
        .map(|k| (0..32usize).map(|j| ((k * 16 + j) & 255) as u8).collect())
        .collect();
    Data { texts, blobs }
}

fn report(w: &str, ops: u64, ns: u128, check: u64) {
    println!("ok workload={w} ops={ops} ns={ns} check={check}");
}

fn open_db(path: &str) -> rusqlite::Result<Connection> {
    // rusqlite's default flags (READ_WRITE | CREATE | URI | NO_MUTEX); std::sql also opens NOMUTEX.
    let flags = OpenFlags::default();
    let db = if path == ":memory:" {
        Connection::open_in_memory_with_flags(flags)?
    } else {
        Connection::open_with_flags(path, flags)?
    };
    db.query_row("PRAGMA journal_mode=WAL", [], |_| Ok(()))?;
    db.execute_batch("PRAGMA synchronous=NORMAL")?;
    db.execute_batch(
        "CREATE TABLE IF NOT EXISTS t (id INTEGER PRIMARY KEY, i INTEGER NOT NULL, s TEXT NOT NULL, r REAL NOT NULL, b BLOB NOT NULL)",
    )?;
    Ok(db)
}

const INSERT: &str = "INSERT INTO t (id, i, s, r, b) VALUES (?, ?, ?, ?, ?)";

fn insert_rows(db: &mut Connection, data: &Data, n: u64) -> rusqlite::Result<()> {
    let tx = db.transaction()?;
    {
        let mut st = tx.prepare(INSERT)?;
        for k in 1..=n {
            let m = (k % 16) as usize;
            st.execute(params![
                k as i64,
                (k * 7) as i64,
                data.texts[m],
                (k as f64) * 0.5,
                data.blobs[m]
            ])?;
        }
    }
    tx.commit()
}

fn count(db: &Connection) -> rusqlite::Result<u64> {
    db.query_row("SELECT COUNT(*) FROM t", [], |r| r.get::<_, i64>(0))
        .map(|c| c as u64)
}

fn w_insert_bulk(name: &str, path: &str, n: u64) -> rusqlite::Result<()> {
    let data = make_data();
    let mut db = open_db(path)?;
    let t0 = Instant::now();
    insert_rows(&mut db, &data, n)?;
    let ns = t0.elapsed().as_nanos();
    report(name, n, ns, count(&db)?);
    Ok(())
}

fn w_insert_autocommit(path: &str, n: u64) -> rusqlite::Result<()> {
    let data = make_data();
    let db = open_db(path)?;
    let t0 = Instant::now();
    {
        let mut st = db.prepare(INSERT)?;
        for k in 1..=n {
            let m = (k % 16) as usize;
            st.execute(params![
                k as i64,
                (k * 7) as i64,
                data.texts[m],
                (k as f64) * 0.5,
                data.blobs[m]
            ])?;
        }
    }
    let ns = t0.elapsed().as_nanos();
    report("insert_autocommit", n, ns, count(&db)?);
    Ok(())
}

fn pk_of(op: u64, rows: u64) -> i64 {
    (op.wrapping_mul(2654435761) % rows + 1) as i64
}

fn w_select_pk(name: &str, path: &str, n: u64, rows: u64) -> rusqlite::Result<()> {
    let data = make_data();
    let mut db = open_db(path)?;
    insert_rows(&mut db, &data, rows)?;
    let mut check: u64 = 0;
    let t0 = Instant::now();
    {
        let mut st = db.prepare("SELECT i, s, r, b FROM t WHERE id = ?")?;
        for op in 0..n {
            let mut q = st.query([pk_of(op, rows)])?;
            if let Some(row) = q.next()? {
                let i: i64 = row.get(0)?;
                let s: String = row.get(1)?;
                let r: f64 = row.get(2)?;
                let b: Vec<u8> = row.get(3)?;
                check = check
                    .wrapping_add(i as u64)
                    .wrapping_add(s.len() as u64)
                    .wrapping_add(r as u64)
                    .wrapping_add(b.len() as u64);
            }
        }
    }
    let ns = t0.elapsed().as_nanos();
    report(name, n, ns, check);
    Ok(())
}

fn w_scan(path: &str, rows: u64) -> rusqlite::Result<()> {
    let data = make_data();
    let mut db = open_db(path)?;
    insert_rows(&mut db, &data, rows)?;
    let t0 = Instant::now();
    let out: Vec<Rec> = {
        let mut st = db.prepare("SELECT id, i, s, r, b FROM t")?;
        let it = st.query_map([], |row| {
            Ok(Rec {
                id: row.get(0)?,
                i: row.get(1)?,
                s: row.get(2)?,
                r: row.get(3)?,
                b: row.get(4)?,
            })
        })?;
        it.collect::<rusqlite::Result<Vec<Rec>>>()?
    };
    let ns = t0.elapsed().as_nanos();
    let mut check: u64 = 0;
    for r in &out {
        check = check
            .wrapping_add(r.id as u64)
            .wrapping_add(r.i as u64)
            .wrapping_add(r.s.len() as u64)
            .wrapping_add(r.r as u64)
            .wrapping_add(r.b.len() as u64);
    }
    report("scan_raw", out.len() as u64, ns, check);
    Ok(())
}

/// Full scan through borrowed values (`Row::get_ref`): no per-row String / Vec allocation.
fn w_scan_ref(path: &str, rows: u64) -> rusqlite::Result<()> {
    let data = make_data();
    let mut db = open_db(path)?;
    insert_rows(&mut db, &data, rows)?;
    let t0 = Instant::now();
    let mut check: u64 = 0;
    let mut n: u64 = 0;
    {
        let mut st = db.prepare("SELECT id, i, s, r, b FROM t")?;
        let mut q = st.query([])?;
        while let Some(row) = q.next()? {
            let id: i64 = row.get(0)?;
            let i: i64 = row.get(1)?;
            let s = row.get_ref(2)?.as_str()?;
            let r: f64 = row.get(3)?;
            let b = row.get_ref(4)?.as_blob()?;
            check = check
                .wrapping_add(id as u64)
                .wrapping_add(i as u64)
                .wrapping_add(s.len() as u64)
                .wrapping_add(r as u64)
                .wrapping_add(b.len() as u64);
            n += 1;
        }
    }
    let ns = t0.elapsed().as_nanos();
    report("scan_ref", n, ns, check);
    Ok(())
}

fn w_aggregate(path: &str, n: u64, rows: u64) -> rusqlite::Result<()> {
    let data = make_data();
    let mut db = open_db(path)?;
    insert_rows(&mut db, &data, rows)?;
    let mut check: u64 = 0;
    let t0 = Instant::now();
    {
        let mut st = db.prepare(
            "SELECT i % 100 AS g, COUNT(*) AS c, SUM(i) AS si, AVG(r) AS ar, MAX(length(s)) AS ml FROM t GROUP BY g ORDER BY g",
        )?;
        for _ in 0..n {
            let mut q = st.query([])?;
            while let Some(row) = q.next()? {
                let g: i64 = row.get(0)?;
                let c: i64 = row.get(1)?;
                let si: i64 = row.get(2)?;
                let ar: f64 = row.get(3)?;
                let ml: i64 = row.get(4)?;
                check = check
                    .wrapping_add(g as u64)
                    .wrapping_add(c as u64)
                    .wrapping_add(si as u64)
                    .wrapping_add(ar as u64)
                    .wrapping_add(ml as u64);
            }
        }
    }
    let ns = t0.elapsed().as_nanos();
    report("aggregate", n, ns, check);
    Ok(())
}

/// One reader thread with its own connection (no pool crate): `ops` point lookups through the
/// connection's prepared-statement cache, like std::sql's per-connection cache.
fn pool_worker(path: &str, tid: u64, ops: u64, rows: u64) -> rusqlite::Result<u64> {
    let db = open_db(path)?;
    let mut check: u64 = 0;
    for op in 0..ops {
        let id = pk_of(
            op.wrapping_mul(31).wrapping_add(tid.wrapping_mul(1000003)),
            rows,
        );
        let mut st = db.prepare_cached("SELECT i, s, r, b FROM t WHERE id = ?")?;
        let mut q = st.query([id])?;
        if let Some(row) = q.next()? {
            let i: i64 = row.get(0)?;
            let s: String = row.get(1)?;
            let r: f64 = row.get(2)?;
            let b: Vec<u8> = row.get(3)?;
            check = check
                .wrapping_add(i as u64)
                .wrapping_add(s.len() as u64)
                .wrapping_add(r as u64)
                .wrapping_add(b.len() as u64);
        }
    }
    Ok(check)
}

fn w_pool_read(path: &str, n: u64, rows: u64, threads: u64) -> rusqlite::Result<()> {
    let data = make_data();
    {
        let mut db = open_db(path)?;
        insert_rows(&mut db, &data, rows)?;
    }
    let per = n / threads;
    let t0 = Instant::now();
    let results: Vec<rusqlite::Result<u64>> = std::thread::scope(|s| {
        let hs: Vec<_> = (0..threads)
            .map(|t| s.spawn(move || pool_worker(path, t, per, rows)))
            .collect();
        hs.into_iter()
            .map(|h| h.join().expect("worker panicked"))
            .collect()
    });
    let ns = t0.elapsed().as_nanos();
    let mut check: u64 = 0;
    for r in results {
        check = check.wrapping_add(r?);
    }
    report("pool_read", per * threads, ns, check);
    Ok(())
}

fn w_version() -> rusqlite::Result<()> {
    let db = Connection::open_in_memory()?;
    let mut st = db.prepare("PRAGMA compile_options")?;
    let opts: Vec<String> = st
        .query_map([], |r| r.get(0))?
        .collect::<rusqlite::Result<_>>()?;
    println!(
        "ok sqlite_version={} driver=rusqlite compile_options={}",
        rusqlite::version(),
        opts.join(",")
    );
    Ok(())
}

fn run(args: &[String]) -> rusqlite::Result<u8> {
    if args[1] == "version" {
        w_version()?;
        return Ok(0);
    }
    if args.len() < 6 {
        return Ok(2);
    }
    let path = args[2].as_str();
    let n: u64 = args[3].parse().unwrap_or(0);
    let rows: u64 = args[4].parse().unwrap_or(0);
    let threads: u64 = args[5].parse().unwrap_or(0);
    match args[1].as_str() {
        "insert_bulk" => w_insert_bulk("insert_bulk", path, n)?,
        "mem_insert_bulk" => w_insert_bulk("mem_insert_bulk", ":memory:", n)?,
        "insert_autocommit" => w_insert_autocommit(path, n)?,
        "select_pk" => w_select_pk("select_pk", path, n, rows)?,
        "mem_select_pk" => w_select_pk("mem_select_pk", ":memory:", n, rows)?,
        "scan_raw" => w_scan(path, rows)?,
        "scan_ref" => w_scan_ref(path, rows)?,
        "aggregate" => w_aggregate(path, n, rows)?,
        "pool_read" if threads > 0 => w_pool_read(path, n, rows, threads)?,
        _ => return Ok(3),
    }
    Ok(0)
}

fn main() -> ExitCode {
    let args: Vec<String> = std::env::args().collect();
    if args.len() < 2 {
        return ExitCode::from(2);
    }
    match run(&args) {
        Ok(rc) => ExitCode::from(rc),
        Err(e) => {
            eprintln!("sql error: {e}");
            ExitCode::from(1)
        }
    }
}
