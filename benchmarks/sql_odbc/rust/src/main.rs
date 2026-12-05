//! std::sql ODBC bench twin: odbc-api over the same ODBC driver (SQL Server) as ../crux/main.cx.
//! Same arguments, SQL, data and `ok workload=.. ops=.. ns=.. check=..` line; see ../README.md.
//!
//! Usage: sql_odbc_bench <workload> <n> <setup_rows> <threads>  ($SQL_BENCH_CONN = ODBC string)
//! Row values are read row-wise with SQLGetData (`CursorRow::get_data` / `get_text` /
//! `get_binary`), the same mechanism the Crux twin uses.

use odbc_api::{
    handles::StatementImpl, ConnectionOptions, Cursor, Environment, IntoParameter, Prepared,
};
use std::time::Instant;

const SETUP_HEAD: &str = "INSERT INTO crux_odbc_bench (id, i, s, r, b) SELECT n, n * 7, CONCAT(N'sqlbench-text-payload-', RIGHT(CONCAT('0', n % 16), 2)), n * 0.5, CAST(REPLICATE(CHAR(65 + n % 16), 32) AS VARBINARY(32)) FROM (SELECT TOP (";
const SETUP_TAIL: &str = ") ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS n FROM sys.all_objects a CROSS JOIN sys.all_objects b) x";

type Res<T> = Result<T, Box<dyn std::error::Error>>;

struct Rec {
    id: i64,
    i: i64,
    s: String,
    r: f64,
    b: Vec<u8>,
}

fn texts() -> Vec<String> {
    (0..16).map(|k| format!("sqlbench-text-payload-{:02}", k)).collect()
}

fn blobs() -> Vec<Vec<u8>> {
    (0..16).map(|k| (0..32).map(|j| ((k * 16 + j) & 255) as u8).collect()).collect()
}

fn pk_of(op: u64, rows: u64) -> i64 {
    (op.wrapping_mul(2654435761) % rows + 1) as i64
}

fn report(w: &str, ops: u64, ns: u128, check: u64) {
    println!("ok workload={w} ops={ops} ns={ns} check={check}");
}

fn reset_table(conn: &odbc_api::Connection<'_>, rows: u64) -> Res<()> {
    conn.execute(
        "IF OBJECT_ID(N'crux_odbc_bench', N'U') IS NOT NULL DROP TABLE crux_odbc_bench",
        (),
        None,
    )?;
    conn.execute(
        "CREATE TABLE crux_odbc_bench (id BIGINT NOT NULL PRIMARY KEY, i BIGINT NOT NULL, s NVARCHAR(64) NOT NULL, r FLOAT NOT NULL, b VARBINARY(32) NOT NULL)",
        (),
        None,
    )?;
    if rows > 0 {
        conn.execute(&format!("{SETUP_HEAD}{rows}{SETUP_TAIL}"), (), None)?;
    }
    Ok(())
}

fn count(conn: &odbc_api::Connection<'_>) -> Res<u64> {
    let mut v: i64 = 0;
    if let Some(mut cur) = conn.execute("SELECT CAST(COUNT(*) AS BIGINT) FROM crux_odbc_bench", (), None)? {
        if let Some(mut row) = cur.next_row()? {
            row.get_data(1, &mut v)?;
        }
    }
    Ok(v as u64)
}

fn insert_bulk(env: &Environment, cs: &str, n: u64) -> Res<()> {
    let conn = env.connect_with_connection_string(cs, ConnectionOptions::default())?;
    reset_table(&conn, 0)?;
    let (texts, blobs) = (texts(), blobs());
    let t0 = Instant::now();
    conn.set_autocommit(false)?;
    {
        let mut st = conn.prepare("INSERT INTO crux_odbc_bench (id, i, s, r, b) VALUES (?, ?, ?, ?, ?)")?;
        for k in 1..=n {
            let m = (k % 16) as usize;
            let (id, i, r) = (k as i64, (k * 7) as i64, k as f64 * 0.5);
            st.execute((
                &id,
                &i,
                &texts[m].as_str().into_parameter(),
                &r,
                &blobs[m].as_slice().into_parameter(),
            ))?;
        }
    }
    conn.commit()?;
    conn.set_autocommit(true)?;
    let ns = t0.elapsed().as_nanos();
    report("insert_bulk", n, ns, count(&conn)?);
    Ok(())
}

/// i + len(s) + r + len(b) of the single row a point lookup returns.
fn read_point(st: &mut Prepared<StatementImpl<'_>>, id: i64, buf: &mut Vec<u8>) -> Res<u64> {
    let mut check = 0u64;
    if let Some(mut cur) = st.execute(&id)? {
        if let Some(mut row) = cur.next_row()? {
            let (mut i, mut r) = (0i64, 0f64);
            row.get_data(1, &mut i)?;
            row.get_text(2, buf)?;
            let s = String::from_utf8(std::mem::take(buf))?;
            row.get_data(3, &mut r)?;
            let mut b = Vec::new();
            row.get_binary(4, &mut b)?;
            check = (i as u64)
                .wrapping_add(s.len() as u64)
                .wrapping_add(r as u64)
                .wrapping_add(b.len() as u64);
            *buf = s.into_bytes();
        }
    }
    Ok(check)
}

fn select_pk(env: &Environment, cs: &str, n: u64, rows: u64) -> Res<()> {
    let conn = env.connect_with_connection_string(cs, ConnectionOptions::default())?;
    reset_table(&conn, rows)?;
    let mut check = 0u64;
    let mut buf = Vec::new();
    let t0 = Instant::now();
    {
        let mut st = conn.prepare("SELECT i, s, r, b FROM crux_odbc_bench WHERE id = ?")?;
        for op in 0..n {
            check = check.wrapping_add(read_point(&mut st, pk_of(op, rows), &mut buf)?);
        }
    }
    let ns = t0.elapsed().as_nanos();
    report("select_pk", n, ns, check);
    Ok(())
}

fn scan(env: &Environment, cs: &str, rows: u64) -> Res<()> {
    let conn = env.connect_with_connection_string(cs, ConnectionOptions::default())?;
    reset_table(&conn, rows)?;
    let mut out: Vec<Rec> = Vec::new();
    let t0 = Instant::now();
    {
        let mut st = conn.prepare("SELECT id, i, s, r, b FROM crux_odbc_bench")?;
        let maybe = st.execute(())?;
        if let Some(mut cur) = maybe {
            let mut sbuf = Vec::new();
            while let Some(mut row) = cur.next_row()? {
                let (mut id, mut i, mut r) = (0i64, 0i64, 0f64);
                row.get_data(1, &mut id)?;
                row.get_data(2, &mut i)?;
                row.get_text(3, &mut sbuf)?;
                row.get_data(4, &mut r)?;
                let mut b = Vec::new();
                row.get_binary(5, &mut b)?;
                out.push(Rec { id, i, s: String::from_utf8(sbuf.clone())?, r, b });
            }
        }
    }
    let ns = t0.elapsed().as_nanos();
    let check = out.iter().fold(0u64, |acc, r| {
        acc.wrapping_add(r.id as u64)
            .wrapping_add(r.i as u64)
            .wrapping_add(r.s.len() as u64)
            .wrapping_add(r.r as u64)
            .wrapping_add(r.b.len() as u64)
    });
    report("scan", out.len() as u64, ns, check);
    Ok(())
}

/// One connection per reader thread, statement prepared once per thread; connections are opened
/// before the clock starts.
fn pool_read(env: &Environment, cs: &str, n: u64, rows: u64, threads: u64) -> Res<()> {
    {
        let conn = env.connect_with_connection_string(cs, ConnectionOptions::default())?;
        reset_table(&conn, rows)?;
    }
    let mut conns = Vec::new();
    for _ in 0..threads {
        conns.push(env.connect_with_connection_string(cs, ConnectionOptions::default())?);
    }
    let per = n / threads;
    let t0 = Instant::now();
    let results: Vec<Result<u64, String>> = std::thread::scope(|sc| {
        let hs: Vec<_> = conns
            .into_iter()
            .enumerate()
            .map(|(tid, conn)| {
                sc.spawn(move || -> Result<u64, String> {
                    let mut st = conn
                        .prepare("SELECT i, s, r, b FROM crux_odbc_bench WHERE id = ?")
                        .map_err(|e| e.to_string())?;
                    let mut buf = Vec::new();
                    let mut check = 0u64;
                    for op in 0..per {
                        let id = pk_of(op.wrapping_mul(31).wrapping_add((tid as u64).wrapping_mul(1000003)), rows);
                        check = check.wrapping_add(read_point(&mut st, id, &mut buf).map_err(|e| e.to_string())?);
                    }
                    Ok(check)
                })
            })
            .collect();
        hs.into_iter().map(|h| h.join().unwrap()).collect()
    });
    let ns = t0.elapsed().as_nanos();
    let mut check = 0u64;
    for r in results {
        check = check.wrapping_add(r?);
    }
    report("pool_read", per * threads, ns, check);
    Ok(())
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let cs = std::env::var("SQL_BENCH_CONN").unwrap_or_default();
    if args.len() < 5 || cs.is_empty() {
        std::process::exit(2);
    }
    let n: u64 = args[2].parse().unwrap_or(0);
    let rows: u64 = args[3].parse().unwrap_or(0);
    let threads: u64 = args[4].parse().unwrap_or(0);
    let env = Environment::new().expect("ODBC environment");
    let r = match args[1].as_str() {
        "insert_bulk" => insert_bulk(&env, &cs, n),
        "select_pk" => select_pk(&env, &cs, n, rows),
        "scan" => scan(&env, &cs, rows),
        "pool_read" if threads > 0 => pool_read(&env, &cs, n, rows, threads),
        _ => std::process::exit(3),
    };
    if let Err(e) = r {
        eprintln!("sql error: {e}");
        std::process::exit(1);
    }
}
