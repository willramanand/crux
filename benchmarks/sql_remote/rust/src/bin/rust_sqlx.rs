use chrono::{NaiveDate, NaiveDateTime};
use rust_decimal::Decimal;
use sql_remote_bench::common::*;
use sqlx::{
    mysql::{MySqlConnectOptions, MySqlPoolOptions, MySqlSslMode},
    AssertSqlSafe, Connection, Executor, MySqlConnection, MySqlPool, Row,
};
use std::str::FromStr;
use std::time::Instant;
use uuid::Uuid;

fn parse_opts(url: &str) -> Res<MySqlConnectOptions> {
    let opts = MySqlConnectOptions::from_str(url)?;
    Ok(opts.ssl_mode(MySqlSslMode::Disabled))
}

async fn connect_mysql(url: &str) -> Res<MySqlConnection> {
    Ok(MySqlConnection::connect_with(&parse_opts(url)?).await?)
}

async fn make_pool(url: &str, max_size: u32) -> Res<MySqlPool> {
    let opts = parse_opts(url)?;
    let pool = MySqlPoolOptions::new()
        .max_connections(max_size)
        .min_connections(max_size)
        .test_before_acquire(false)
        .connect_with(opts)
        .await?;
    let mut held = Vec::with_capacity(max_size as usize);
    for _ in 0..max_size {
        held.push(pool.acquire().await?);
    }
    drop(held);
    Ok(pool)
}

async fn reset_table(conn: &mut MySqlConnection, rows: u64) -> Res<()> {
    conn.execute(MYSQL.drop).await?;
    conn.execute(MYSQL.create).await?;
    if rows > 0 {
        if let Some(pre) = MYSQL.pre {
            conn.execute(pre).await?;
        }
        conn.execute(AssertSqlSafe(format!("{}{rows}{}", MYSQL.head, MYSQL.tail)))
            .await?;
    }
    Ok(())
}

async fn reset_rich_table(conn: &mut MySqlConnection, rows: u64) -> Res<()> {
    conn.execute(MYSQL.rich_drop).await?;
    conn.execute(MYSQL.rich_create).await?;
    if rows > 0 {
        if let Some(pre) = MYSQL.pre {
            conn.execute(pre).await?;
        }
        conn.execute(AssertSqlSafe(format!(
            "{}{rows}{}",
            MYSQL.rich_head, MYSQL.rich_tail
        )))
        .await?;
    }
    Ok(())
}

async fn count(conn: &mut MySqlConnection) -> Res<u64> {
    let row = sqlx::query("SELECT COUNT(*) FROM crux_remote_bench")
        .fetch_one(&mut *conn)
        .await?;
    let c: i64 = row.try_get(0)?;
    Ok(c as u64)
}

async fn insert_bulk(url: &str, n: u64) -> Res<()> {
    let mut conn = connect_mysql(url).await?;
    reset_table(&mut conn, 0).await?;
    let (texts, blobs) = (texts(), blobs());
    let t0 = Instant::now();
    {
        let mut tx = conn.begin().await?;
        for k in 1..=n {
            let m = (k % 16) as usize;
            sqlx::query("INSERT INTO crux_remote_bench (id, i, s, r, b) VALUES (?, ?, ?, ?, ?)")
                .bind(k as i64)
                .bind((k * 7) as i64)
                .bind(&texts[m])
                .bind(k as f64 * 0.5)
                .bind(&blobs[m])
                .execute(&mut *tx)
                .await?;
        }
        tx.commit().await?;
    }
    let ns = t0.elapsed().as_nanos();
    report("insert_bulk", n, ns, count(&mut conn).await?);
    Ok(())
}

async fn insert_chunked(url: &str, n: u64, chunk_size: usize, workload: &str) -> Res<()> {
    let mut conn = connect_mysql(url).await?;
    reset_table(&mut conn, 0).await?;
    let (texts, blobs) = (texts(), blobs());
    let t0 = Instant::now();
    {
        let mut tx = conn.begin().await?;
        let full_sql = multi_insert_sql_qmark(chunk_size);
        let mut start = 1u64;
        while start <= n {
            let take = ((n - start + 1) as usize).min(chunk_size);
            let sql = if take == chunk_size {
                AssertSqlSafe(full_sql.clone())
            } else {
                AssertSqlSafe(multi_insert_sql_qmark(take))
            };
            let mut q = sqlx::query(sql);
            for off in 0..take {
                let k = start + off as u64;
                let m = (k % 16) as usize;
                q = q
                    .bind(k as i64)
                    .bind((k * 7) as i64)
                    .bind(&texts[m])
                    .bind(k as f64 * 0.5)
                    .bind(&blobs[m]);
            }
            q.execute(&mut *tx).await?;
            start += take as u64;
        }
        tx.commit().await?;
    }
    let ns = t0.elapsed().as_nanos();
    report(workload, n, ns, count(&mut conn).await?);
    Ok(())
}

async fn batch(url: &str, n: u64) -> Res<()> {
    let mut conn = connect_mysql(url).await?;
    reset_table(&mut conn, 0).await?;
    let (texts, blobs) = (texts(), blobs());
    let total_pairs = n / 2;
    let mut check = 0u64;
    let t0 = Instant::now();
    let mut done = 0u64;
    while done < total_pairs {
        let chunk = (total_pairs - done).min(BATCH_PAIRS);
        let mut tx = conn.begin().await?;
        for k in 0..chunk {
            let id = (done + k + 1) as i64;
            let m = ((done + k + 1) % 16) as usize;
            sqlx::query("INSERT INTO crux_remote_bench (id, i, s, r, b) VALUES (?, ?, ?, ?, ?)")
                .bind(id)
                .bind(id * 7)
                .bind(&texts[m])
                .bind(id as f64 * 0.5)
                .bind(&blobs[m])
                .execute(&mut *tx)
                .await?;
        }
        for k in 0..chunk {
            let id = (done + k + 1) as i64;
            let row = sqlx::query("SELECT i, s, r, b FROM crux_remote_bench WHERE id = ?")
                .bind(id)
                .fetch_one(&mut *tx)
                .await?;
            let i: i64 = row.try_get(0)?;
            let s: &str = row.try_get(1)?;
            let r: f64 = row.try_get(2)?;
            let b: &[u8] = row.try_get(3)?;
            check = check
                .wrapping_add(i as u64)
                .wrapping_add(s.len() as u64)
                .wrapping_add(r as u64)
                .wrapping_add(b.len() as u64);
        }
        tx.commit().await?;
        done += chunk;
    }
    let ns = t0.elapsed().as_nanos();
    report("batch", total_pairs * 2, ns, check);
    Ok(())
}

async fn select_pk(url: &str, n: u64, rows: u64) -> Res<()> {
    let mut conn = connect_mysql(url).await?;
    reset_table(&mut conn, rows).await?;
    let mut check = 0u64;
    let t0 = Instant::now();
    for op in 0..n {
        let id = pk_of(op, rows);
        let row = sqlx::query("SELECT i, s, r, b FROM crux_remote_bench WHERE id = ?")
            .bind(id)
            .fetch_one(&mut conn)
            .await?;
        let i: i64 = row.try_get(0)?;
        let s: &str = row.try_get(1)?;
        let r: f64 = row.try_get(2)?;
        let b: &[u8] = row.try_get(3)?;
        check = check
            .wrapping_add(i as u64)
            .wrapping_add(s.len() as u64)
            .wrapping_add(r as u64)
            .wrapping_add(b.len() as u64);
    }
    let ns = t0.elapsed().as_nanos();
    report("select_pk", n, ns, check);
    Ok(())
}

async fn scan(url: &str, rows: u64) -> Res<()> {
    let mut conn = connect_mysql(url).await?;
    reset_table(&mut conn, rows).await?;
    let mut out = Vec::with_capacity(rows as usize);
    let t0 = Instant::now();
    let qrows = sqlx::query("SELECT id, i, s, r, b FROM crux_remote_bench")
        .fetch_all(&mut conn)
        .await?;
    for row in qrows {
        out.push(Rec {
            id: row.try_get(0)?,
            i: row.try_get(1)?,
            s: row.try_get(2)?,
            r: row.try_get(3)?,
            b: row.try_get(4)?,
        });
    }
    let ns = t0.elapsed().as_nanos();
    let check = out.iter().fold(0u64, |acc, r| acc.wrapping_add(rec_check(r)));
    report("scan", out.len() as u64, ns, check);
    Ok(())
}

async fn scan_rich(url: &str, rows: u64) -> Res<()> {
    let mut conn = connect_mysql(url).await?;
    reset_rich_table(&mut conn, rows).await?;
    let mut out = Vec::with_capacity(rows as usize);
    let t0 = Instant::now();
    let qrows = sqlx::query(
        "SELECT id, b_flag, i32_val, i64_val, f64_val, dec_val, d_val, ts_val, u_val, bin_val FROM crux_remote_rich",
    )
    .fetch_all(&mut conn)
    .await?;
    for row in qrows {
        let u_str: Option<String> = row.try_get(8)?;
        let u_val = match u_str {
            Some(s) => Some(Uuid::parse_str(s.trim())?),
            None => None,
        };
        out.push(RichRec {
            id: row.try_get(0)?,
            b_flag: row.try_get(1)?,
            i32_val: row.try_get(2)?,
            i64_val: row.try_get(3)?,
            f64_val: row.try_get(4)?,
            dec_val: row.try_get::<Option<Decimal>, _>(5)?,
            d_val: row.try_get::<Option<NaiveDate>, _>(6)?,
            ts_val: row.try_get::<Option<NaiveDateTime>, _>(7)?,
            u_val,
            bin_val: row.try_get::<Option<Vec<u8>>, _>(9)?,
        });
    }
    let ns = t0.elapsed().as_nanos();
    let check = out.iter().fold(0u64, |acc, r| acc.wrapping_add(rich_check(r)));
    report("scan_rich", out.len() as u64, ns, check);
    Ok(())
}

async fn run_pooled_tasks(pool: MySqlPool, n_tasks: u64, per: u64, rows: u64) -> Res<u64> {
    let mut handles = Vec::with_capacity(n_tasks as usize);
    for tid in 0..n_tasks {
        let p = pool.clone();
        handles.push(tokio::spawn(async move {
            let mut check = 0u64;
            for op in 0..per {
                let id = pk_of(
                    op.wrapping_mul(31).wrapping_add(tid.wrapping_mul(1000003)),
                    rows,
                );
                let row = sqlx::query("SELECT i, s, r, b FROM crux_remote_bench WHERE id = ?")
                    .bind(id)
                    .fetch_one(&p)
                    .await
                    .map_err(|e| e.to_string())?;
                let i: i64 = row.try_get(0).map_err(|e| e.to_string())?;
                let s: &str = row.try_get(1).map_err(|e| e.to_string())?;
                let r: f64 = row.try_get(2).map_err(|e| e.to_string())?;
                let b: &[u8] = row.try_get(3).map_err(|e| e.to_string())?;
                check = check
                    .wrapping_add(i as u64)
                    .wrapping_add(s.len() as u64)
                    .wrapping_add(r as u64)
                    .wrapping_add(b.len() as u64);
            }
            Ok::<u64, String>(check)
        }));
    }
    let mut check = 0u64;
    for h in handles {
        check = check.wrapping_add(h.await.map_err(|e| e.to_string())??);
    }
    Ok(check)
}

async fn pool_read(url: &str, n: u64, rows: u64, threads: u64) -> Res<()> {
    {
        let mut conn = connect_mysql(url).await?;
        reset_table(&mut conn, rows).await?;
    }
    let pool = make_pool(url, threads as u32).await?;
    let per = n / threads;
    let t0 = Instant::now();
    let check = run_pooled_tasks(pool, threads, per, rows).await?;
    let ns = t0.elapsed().as_nanos();
    report("pool_read", per * threads, ns, check);
    Ok(())
}

async fn concurrent(url: &str, n: u64, rows: u64, concurrency: u64) -> Res<()> {
    {
        let mut conn = connect_mysql(url).await?;
        reset_table(&mut conn, rows).await?;
    }
    let pool_size = (concurrency as usize).clamp(1, POOL_CONNS_CONCURRENT) as u32;
    let pool = make_pool(url, pool_size).await?;
    let per = (n / concurrency).max(1);
    let t0 = Instant::now();
    let check = run_pooled_tasks(pool, concurrency, per, rows).await?;
    let ns = t0.elapsed().as_nanos();
    report("concurrent", per * concurrency, ns, check);
    Ok(())
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let url = std::env::var("SQL_BENCH_URL").unwrap_or_default();
    if args.len() < 5 || url.is_empty() {
        std::process::exit(2);
    }
    let w = args[1].as_str();
    let n: u64 = args[2].parse().unwrap_or(0);
    let rows: u64 = args[3].parse().unwrap_or(0);
    let threads: u64 = args[4].parse().unwrap_or(0);

    let res = match w {
        "concurrent" => {
            if threads == 0 {
                std::process::exit(2);
            }
            let rt = tokio::runtime::Builder::new_current_thread()
                .enable_all()
                .build()
                .expect("tokio current_thread runtime");
            rt.block_on(concurrent(&url, n, rows, threads))
        }
        "pool_read" => {
            if threads == 0 {
                std::process::exit(2);
            }
            let rt = tokio::runtime::Builder::new_multi_thread()
                .worker_threads(threads as usize)
                .enable_all()
                .build()
                .expect("tokio multi_thread runtime");
            rt.block_on(pool_read(&url, n, rows, threads))
        }
        _ => {
            let rt = tokio::runtime::Builder::new_current_thread()
                .enable_all()
                .build()
                .expect("tokio runtime");
            rt.block_on(async {
                match w {
                    "insert_bulk" => insert_bulk(&url, n).await,
                    "insert_batch" => {
                        insert_chunked(&url, n, INSERT_BATCH_CHUNK_PG_MYSQL, "insert_batch").await
                    }
                    "bulk" => insert_chunked(&url, n, BULK_MYSQL_CHUNK, "bulk").await,
                    "batch" => batch(&url, n).await,
                    "select_pk" => select_pk(&url, n, rows).await,
                    "scan" => scan(&url, rows).await,
                    "scan_rich" => scan_rich(&url, rows).await,
                    _ => std::process::exit(3),
                }
            })
        }
    };

    if let Err(e) = res {
        eprintln!("sql error: {e}");
        std::process::exit(1);
    }
}
