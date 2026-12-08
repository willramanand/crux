use chrono::{NaiveDate, NaiveDateTime};
use mysql::prelude::*;
use mysql::{Conn, Opts, OptsBuilder, Pool, PoolConstraints, PoolOpts, TxOpts, Value};
use rust_decimal::Decimal;
use sql_remote_bench::common::*;
use std::time::Instant;
use uuid::Uuid;

fn make_opts(url: &str) -> Res<Opts> {
    let clean = url.split('?').next().unwrap_or(url);
    let base = Opts::from_url(clean)?;
    let builder = OptsBuilder::from_opts(base).ssl_opts(None);
    Ok(Opts::from(builder))
}

fn reset_table(conn: &mut Conn, rows: u64) -> Res<()> {
    conn.query_drop(MYSQL.drop)?;
    conn.query_drop(MYSQL.create)?;
    if rows > 0 {
        if let Some(pre) = MYSQL.pre {
            conn.query_drop(pre)?;
        }
        conn.query_drop(format!("{}{rows}{}", MYSQL.head, MYSQL.tail))?;
    }
    Ok(())
}

fn reset_rich_table(conn: &mut Conn, rows: u64) -> Res<()> {
    conn.query_drop(MYSQL.rich_drop)?;
    conn.query_drop(MYSQL.rich_create)?;
    if rows > 0 {
        if let Some(pre) = MYSQL.pre {
            conn.query_drop(pre)?;
        }
        conn.query_drop(format!("{}{rows}{}", MYSQL.rich_head, MYSQL.rich_tail))?;
    }
    Ok(())
}

fn count(conn: &mut Conn) -> Res<u64> {
    let c: i64 = conn
        .query_first("SELECT COUNT(*) FROM crux_remote_bench")?
        .unwrap_or(0);
    Ok(c as u64)
}

fn insert_bulk(url: &str, n: u64) -> Res<()> {
    let mut conn = Conn::new(make_opts(url)?)?;
    reset_table(&mut conn, 0)?;
    let (texts, blobs) = (texts(), blobs());
    let t0 = Instant::now();
    {
        let mut tx = conn.start_transaction(TxOpts::default())?;
        let st = tx.prep("INSERT INTO crux_remote_bench (id, i, s, r, b) VALUES (?, ?, ?, ?, ?)")?;
        for k in 1..=n {
            let m = (k % 16) as usize;
            tx.exec_drop(
                &st,
                (
                    k as i64,
                    (k * 7) as i64,
                    &texts[m],
                    k as f64 * 0.5,
                    &blobs[m],
                ),
            )?;
        }
        tx.commit()?;
    }
    let ns = t0.elapsed().as_nanos();
    report("insert_bulk", n, ns, count(&mut conn)?);
    Ok(())
}

fn insert_chunked(url: &str, n: u64, chunk_size: usize, workload: &str) -> Res<()> {
    let mut conn = Conn::new(make_opts(url)?)?;
    reset_table(&mut conn, 0)?;
    let (texts, blobs) = (texts(), blobs());
    let t0 = Instant::now();
    {
        let mut tx = conn.start_transaction(TxOpts::default())?;
        let full_sql = multi_insert_sql_qmark(chunk_size);
        let full_st = tx.prep(&full_sql)?;
        let mut start = 1u64;
        while start <= n {
            let take = ((n - start + 1) as usize).min(chunk_size);
            let mut vals: Vec<Value> = Vec::with_capacity(take * 5);
            for off in 0..take {
                let k = start + off as u64;
                let m = (k % 16) as usize;
                vals.push(Value::Int(k as i64));
                vals.push(Value::Int((k * 7) as i64));
                vals.push(Value::Bytes(texts[m].as_bytes().to_vec()));
                vals.push(Value::Double(k as f64 * 0.5));
                vals.push(Value::Bytes(blobs[m].clone()));
            }
            if take == chunk_size {
                tx.exec_drop(&full_st, vals)?;
            } else {
                let tail_sql = multi_insert_sql_qmark(take);
                tx.exec_drop(tail_sql, vals)?;
            }
            start += take as u64;
        }
        tx.commit()?;
    }
    let ns = t0.elapsed().as_nanos();
    report(workload, n, ns, count(&mut conn)?);
    Ok(())
}

fn batch(url: &str, n: u64) -> Res<()> {
    let mut conn = Conn::new(make_opts(url)?)?;
    reset_table(&mut conn, 0)?;
    let (texts, blobs) = (texts(), blobs());
    let total_pairs = n / 2;
    let ins_st =
        conn.prep("INSERT INTO crux_remote_bench (id, i, s, r, b) VALUES (?, ?, ?, ?, ?)")?;
    let sel_st = conn.prep("SELECT i, s, r, b FROM crux_remote_bench WHERE id = ?")?;
    let mut check = 0u64;
    let t0 = Instant::now();
    let mut done = 0u64;
    while done < total_pairs {
        let chunk = (total_pairs - done).min(BATCH_PAIRS);
        let mut tx = conn.start_transaction(TxOpts::default())?;
        for k in 0..chunk {
            let id = (done + k + 1) as i64;
            let m = ((done + k + 1) % 16) as usize;
            tx.exec_drop(
                &ins_st,
                (id, id * 7, &texts[m], id as f64 * 0.5, &blobs[m]),
            )?;
        }
        for k in 0..chunk {
            let id = (done + k + 1) as i64;
            if let Some((i, s, r, b)) = tx.exec_first::<(i64, String, f64, Vec<u8>), _, _>(&sel_st, (id,))? {
                check = check
                    .wrapping_add(i as u64)
                    .wrapping_add(s.len() as u64)
                    .wrapping_add(r as u64)
                    .wrapping_add(b.len() as u64);
            }
        }
        tx.commit()?;
        done += chunk;
    }
    let ns = t0.elapsed().as_nanos();
    report("batch", total_pairs * 2, ns, check);
    Ok(())
}

fn select_pk(url: &str, n: u64, rows: u64) -> Res<()> {
    let mut conn = Conn::new(make_opts(url)?)?;
    reset_table(&mut conn, rows)?;
    let mut check = 0u64;
    let t0 = Instant::now();
    let st = conn.prep("SELECT i, s, r, b FROM crux_remote_bench WHERE id = ?")?;
    for op in 0..n {
        let id = pk_of(op, rows);
        if let Some((i, s, r, b)) = conn.exec_first::<(i64, String, f64, Vec<u8>), _, _>(&st, (id,))? {
            check = check
                .wrapping_add(i as u64)
                .wrapping_add(s.len() as u64)
                .wrapping_add(r as u64)
                .wrapping_add(b.len() as u64);
        }
    }
    let ns = t0.elapsed().as_nanos();
    report("select_pk", n, ns, check);
    Ok(())
}

fn scan(url: &str, rows: u64) -> Res<()> {
    let mut conn = Conn::new(make_opts(url)?)?;
    reset_table(&mut conn, rows)?;
    let mut out = Vec::with_capacity(rows as usize);
    let t0 = Instant::now();
    let st = conn.prep("SELECT id, i, s, r, b FROM crux_remote_bench")?;
    let mut res = conn.exec_iter(&st, ())?;
    for row_res in res.iter().unwrap() {
        let mut row = row_res?;
        out.push(Rec {
            id: row.take(0).unwrap(),
            i: row.take(1).unwrap(),
            s: row.take(2).unwrap(),
            r: row.take(3).unwrap(),
            b: row.take(4).unwrap(),
        });
    }
    drop(res);
    let ns = t0.elapsed().as_nanos();
    let check = out.iter().fold(0u64, |acc, r| acc.wrapping_add(rec_check(r)));
    report("scan", out.len() as u64, ns, check);
    Ok(())
}

fn scan_rich(url: &str, rows: u64) -> Res<()> {
    let mut conn = Conn::new(make_opts(url)?)?;
    reset_rich_table(&mut conn, rows)?;
    let mut out = Vec::with_capacity(rows as usize);
    let t0 = Instant::now();
    let st = conn.prep(
        "SELECT id, b_flag, i32_val, i64_val, f64_val, dec_val, d_val, ts_val, u_val, bin_val FROM crux_remote_rich",
    )?;
    let mut res = conn.exec_iter(&st, ())?;
    for row_res in res.iter().unwrap() {
        let mut row = row_res?;
        let u_str: Option<String> = row.take(8).unwrap();
        let u_val = match u_str {
            Some(s) => Some(Uuid::parse_str(s.trim())?),
            None => None,
        };
        out.push(RichRec {
            id: row.take(0).unwrap(),
            b_flag: row.take(1).unwrap(),
            i32_val: row.take(2).unwrap(),
            i64_val: row.take(3).unwrap(),
            f64_val: row.take(4).unwrap(),
            dec_val: row.take::<Option<Decimal>, _>(5).unwrap(),
            d_val: row.take::<Option<NaiveDate>, _>(6).unwrap(),
            ts_val: row.take::<Option<NaiveDateTime>, _>(7).unwrap(),
            u_val,
            bin_val: row.take::<Option<Vec<u8>>, _>(9).unwrap(),
        });
    }
    drop(res);
    let ns = t0.elapsed().as_nanos();
    let check = out.iter().fold(0u64, |acc, r| acc.wrapping_add(rich_check(r)));
    report("scan_rich", out.len() as u64, ns, check);
    Ok(())
}

fn pool_read(url: &str, n: u64, rows: u64, threads: u64) -> Res<()> {
    {
        let mut conn = Conn::new(make_opts(url)?)?;
        reset_table(&mut conn, rows)?;
    }
    let base = make_opts(url)?;
    let constraints = PoolConstraints::new(threads as usize, threads as usize).unwrap();
    let pool = Pool::new(
        OptsBuilder::from_opts(base).pool_opts(
            PoolOpts::default()
                .with_constraints(constraints)
                .with_reset_connection(false),
        ),
    )?;
    {
        let mut held = Vec::with_capacity(threads as usize);
        for _ in 0..threads {
            held.push(pool.get_conn()?);
        }
    }
    let per = n / threads;
    let t0 = Instant::now();
    let results: Vec<Result<u64, String>> = std::thread::scope(|sc| {
        let hs: Vec<_> = (0..threads)
            .map(|tid| {
                let p = pool.clone();
                sc.spawn(move || -> Result<u64, String> {
                    let mut check = 0u64;
                    for op in 0..per {
                        let id = pk_of(
                            op.wrapping_mul(31).wrapping_add(tid.wrapping_mul(1000003)),
                            rows,
                        );
                        let mut conn = p.get_conn().map_err(|e| e.to_string())?;
                        if let Some((i, s, r, b)) = conn
                            .exec_first::<(i64, String, f64, Vec<u8>), _, _>(
                                "SELECT i, s, r, b FROM crux_remote_bench WHERE id = ?",
                                (id,),
                            )
                            .map_err(|e| e.to_string())?
                        {
                            check = check
                                .wrapping_add(i as u64)
                                .wrapping_add(s.len() as u64)
                                .wrapping_add(r as u64)
                                .wrapping_add(b.len() as u64);
                        }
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
    let url = std::env::var("SQL_BENCH_URL").unwrap_or_default();
    if args.len() < 5 || url.is_empty() {
        std::process::exit(2);
    }
    let n: u64 = args[2].parse().unwrap_or(0);
    let rows: u64 = args[3].parse().unwrap_or(0);
    let threads: u64 = args[4].parse().unwrap_or(0);
    let r = match args[1].as_str() {
        "insert_bulk" => insert_bulk(&url, n),
        "insert_batch" => insert_chunked(&url, n, INSERT_BATCH_CHUNK_PG_MYSQL, "insert_batch"),
        "bulk" => insert_chunked(&url, n, BULK_MYSQL_CHUNK, "bulk"),
        "batch" => batch(&url, n),
        "select_pk" => select_pk(&url, n, rows),
        "scan" => scan(&url, rows),
        "scan_rich" => scan_rich(&url, rows),
        "pool_read" if threads > 0 => pool_read(&url, n, rows, threads),
        _ => std::process::exit(3),
    };
    if let Err(e) = r {
        eprintln!("sql error: {e}");
        std::process::exit(1);
    }
}
