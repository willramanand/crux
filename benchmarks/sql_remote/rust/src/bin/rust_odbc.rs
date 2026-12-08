use chrono::NaiveDateTime;
use odbc_api::{
    handles::StatementImpl, parameter::InputParameter, Bit, ConnectionOptions, Cursor,
    Environment, IntoParameter, Prepared,
};
use rust_decimal::Decimal;
use sql_remote_bench::common::*;
use std::str::FromStr;
use std::time::Instant;
use uuid::Uuid;

fn reset_table(conn: &odbc_api::Connection<'_>, rows: u64) -> Res<()> {
    let d = ddl();
    conn.execute(d.drop, (), None)?;
    conn.execute(d.create, (), None)?;
    if rows > 0 {
        if let Some(pre) = d.pre {
            conn.execute(pre, (), None)?;
        }
        conn.execute(&format!("{}{rows}{}", d.head, d.tail), (), None)?;
    }
    Ok(())
}

fn reset_rich_table(conn: &odbc_api::Connection<'_>, rows: u64) -> Res<()> {
    let d = ddl();
    conn.execute(d.rich_drop, (), None)?;
    conn.execute(d.rich_create, (), None)?;
    if rows > 0 {
        if let Some(pre) = d.pre {
            conn.execute(pre, (), None)?;
        }
        conn.execute(&format!("{}{rows}{}", d.rich_head, d.rich_tail), (), None)?;
    }
    Ok(())
}

fn count(conn: &odbc_api::Connection<'_>) -> Res<u64> {
    let mut v: i64 = 0;
    if let Some(mut cur) = conn.execute("SELECT COUNT(*) FROM crux_remote_bench", (), None)? {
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
        let mut st = conn.prepare(
            "INSERT INTO crux_remote_bench (id, i, s, r, b) VALUES (?, ?, ?, ?, ?)",
        )?;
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

fn insert_batch(env: &Environment, cs: &str, n: u64) -> Res<()> {
    let conn = env.connect_with_connection_string(cs, ConnectionOptions::default())?;
    reset_table(&conn, 0)?;
    let (texts, blobs) = (texts(), blobs());
    let chunk_size = insert_batch_chunk();
    let t0 = Instant::now();
    conn.set_autocommit(false)?;
    {
        let full_sql = multi_insert_sql_qmark(chunk_size);
        let mut full_st = conn.prepare(&full_sql)?;
        let mut start = 1u64;
        while start <= n {
            let take = ((n - start + 1) as usize).min(chunk_size);
            let mut ids = Vec::with_capacity(take);
            let mut is = Vec::with_capacity(take);
            let mut rs = Vec::with_capacity(take);
            let mut ms = Vec::with_capacity(take);
            for off in 0..take {
                let k = start + off as u64;
                ids.push(k as i64);
                is.push((k * 7) as i64);
                rs.push(k as f64 * 0.5);
                ms.push((k % 16) as usize);
            }
            let mut params: Vec<Box<dyn InputParameter>> = Vec::with_capacity(take * 5);
            for off in 0..take {
                let m = ms[off];
                params.push(Box::new(ids[off].into_parameter()));
                params.push(Box::new(is[off].into_parameter()));
                params.push(Box::new(texts[m].as_str().into_parameter()));
                params.push(Box::new(rs[off].into_parameter()));
                params.push(Box::new(blobs[m].as_slice().into_parameter()));
            }
            if take == chunk_size {
                full_st.execute(params.as_slice())?;
            } else {
                let tail_sql = multi_insert_sql_qmark(take);
                conn.execute(&tail_sql, params.as_slice(), None)?;
            }
            start += take as u64;
        }
    }
    conn.commit()?;
    conn.set_autocommit(true)?;
    let ns = t0.elapsed().as_nanos();
    report("insert_batch", n, ns, count(&conn)?);
    Ok(())
}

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
        let mut st = conn.prepare("SELECT i, s, r, b FROM crux_remote_bench WHERE id = ?")?;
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
    let mut out: Vec<Rec> = Vec::with_capacity(rows as usize);
    let t0 = Instant::now();
    {
        let mut st = conn.prepare("SELECT id, i, s, r, b FROM crux_remote_bench")?;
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
                out.push(Rec {
                    id,
                    i,
                    s: String::from_utf8(sbuf.clone())?,
                    r,
                    b,
                });
            }
        }
    }
    let ns = t0.elapsed().as_nanos();
    let check = out.iter().fold(0u64, |acc, r| acc.wrapping_add(rec_check(r)));
    report("scan", out.len() as u64, ns, check);
    Ok(())
}

fn parse_odbc_ts(s: &str) -> Res<NaiveDateTime> {
    let s = s.trim();
    if let Ok(ts) = NaiveDateTime::parse_from_str(s, "%Y-%m-%d %H:%M:%S%.f") {
        return Ok(ts);
    }
    Ok(NaiveDateTime::parse_from_str(s, "%Y-%m-%d %H:%M:%S")?)
}

fn scan_rich(env: &Environment, cs: &str, rows: u64) -> Res<()> {
    let conn = env.connect_with_connection_string(cs, ConnectionOptions::default())?;
    reset_rich_table(&conn, rows)?;
    let mut out: Vec<RichRec> = Vec::with_capacity(rows as usize);
    let t0 = Instant::now();
    {
        let mut st = conn.prepare(
            "SELECT id, b_flag, i32_val, i64_val, f64_val, dec_val, d_val, ts_val, u_val, bin_val FROM crux_remote_rich",
        )?;
        let maybe = st.execute(())?;
        if let Some(mut cur) = maybe {
            let mut buf = Vec::new();
            while let Some(mut row) = cur.next_row()? {
                let (mut id, mut i32_val, mut i64_val, mut f64_val) = (0i64, 0i32, 0i64, 0f64);
                let mut b_bit = Bit(0);
                row.get_data(1, &mut id)?;
                row.get_data(2, &mut b_bit)?;
                row.get_data(3, &mut i32_val)?;
                row.get_data(4, &mut i64_val)?;
                row.get_data(5, &mut f64_val)?;
                let dec_val = if row.get_text(6, &mut buf)? {
                    Some(Decimal::from_str(std::str::from_utf8(&buf)?.trim())?)
                } else {
                    None
                };
                let d_val = if row.get_text(7, &mut buf)? {
                    Some(chrono::NaiveDate::parse_from_str(
                        std::str::from_utf8(&buf)?.trim(),
                        "%Y-%m-%d",
                    )?)
                } else {
                    None
                };
                let ts_val = if row.get_text(8, &mut buf)? {
                    Some(parse_odbc_ts(std::str::from_utf8(&buf)?)?)
                } else {
                    None
                };
                let u_val = if row.get_text(9, &mut buf)? {
                    Some(Uuid::parse_str(std::str::from_utf8(&buf)?.trim())?)
                } else {
                    None
                };
                let mut bin = Vec::new();
                let bin_val = if row.get_binary(10, &mut bin)? {
                    Some(bin)
                } else {
                    None
                };
                out.push(RichRec {
                    id,
                    b_flag: b_bit.as_bool(),
                    i32_val,
                    i64_val,
                    f64_val,
                    dec_val,
                    d_val,
                    ts_val,
                    u_val,
                    bin_val,
                });
            }
        }
    }
    let ns = t0.elapsed().as_nanos();
    let check = out.iter().fold(0u64, |acc, r| acc.wrapping_add(rich_check(r)));
    report("scan_rich", out.len() as u64, ns, check);
    Ok(())
}

fn pool_read(env: &Environment, cs: &str, n: u64, rows: u64, threads: u64) -> Res<()> {
    {
        let conn = env.connect_with_connection_string(cs, ConnectionOptions::default())?;
        reset_table(&conn, rows)?;
    }
    let mut conns = Vec::with_capacity(threads as usize);
    for _ in 0..threads {
        conns.push(env.connect_with_connection_string(cs, ConnectionOptions::default())?);
    }
    let pool = std::sync::Mutex::new(conns);
    let per = n / threads;
    let t0 = Instant::now();
    let results: Vec<Result<u64, String>> = std::thread::scope(|sc| {
        let hs: Vec<_> = (0..threads)
            .map(|tid| {
                let pool_ref = &pool;
                sc.spawn(move || -> Result<u64, String> {
                    let mut buf = Vec::new();
                    let mut check = 0u64;
                    for op in 0..per {
                        let id = pk_of(
                            op.wrapping_mul(31).wrapping_add(tid.wrapping_mul(1000003)),
                            rows,
                        );
                        let conn = {
                            let mut guard = pool_ref.lock().unwrap();
                            guard.pop().ok_or_else(|| "empty ODBC pool".to_string())?
                        };
                        let res = (|| -> Res<u64> {
                            let mut row_sum = 0u64;
                            if let Some(mut cur) = conn.execute(
                                "SELECT i, s, r, b FROM crux_remote_bench WHERE id = ?",
                                &id,
                                None,
                            )? {
                                if let Some(mut row) = cur.next_row()? {
                                    let (mut i, mut r) = (0i64, 0f64);
                                    row.get_data(1, &mut i)?;
                                    row.get_text(2, &mut buf)?;
                                    let s = String::from_utf8(std::mem::take(&mut buf))?;
                                    row.get_data(3, &mut r)?;
                                    let mut b = Vec::new();
                                    row.get_binary(4, &mut b)?;
                                    row_sum = (i as u64)
                                        .wrapping_add(s.len() as u64)
                                        .wrapping_add(r as u64)
                                        .wrapping_add(b.len() as u64);
                                    buf = s.into_bytes();
                                }
                            }
                            Ok(row_sum)
                        })();
                        {
                            let mut guard = pool_ref.lock().unwrap();
                            guard.push(conn);
                        }
                        check = check.wrapping_add(res.map_err(|e| e.to_string())?);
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
        "insert_batch" => insert_batch(&env, &cs, n),
        "select_pk" => select_pk(&env, &cs, n, rows),
        "scan" => scan(&env, &cs, rows),
        "scan_rich" => scan_rich(&env, &cs, rows),
        "pool_read" if threads > 0 => pool_read(&env, &cs, n, rows, threads),
        _ => std::process::exit(3),
    };
    if let Err(e) = r {
        eprintln!("sql error: {e}");
        std::process::exit(1);
    }
}
