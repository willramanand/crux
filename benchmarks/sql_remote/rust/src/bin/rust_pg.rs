use chrono::{NaiveDate, NaiveDateTime};
use deadpool_postgres::{Config, PoolConfig, Runtime};
use futures::future::{try_join_all, Either, TryFutureExt};
use rust_decimal::Decimal;
use sql_remote_bench::common::*;
use std::time::Instant;
use tokio_postgres::{binary_copy::BinaryCopyInWriter, types::ToSql, types::Type, Client, NoTls};
use uuid::Uuid;

async fn connect_pg(url: &str) -> Res<Client> {
    let (client, connection) = tokio_postgres::connect(url, NoTls).await?;
    tokio::spawn(async move {
        if let Err(e) = connection.await {
            eprintln!("pg connection error: {e}");
        }
    });
    Ok(client)
}

fn make_pool(url: &str, max_size: usize) -> Res<deadpool_postgres::Pool> {
    let mut cfg = Config::new();
    cfg.url = Some(url.to_string());
    cfg.pool = Some(PoolConfig::new(max_size));
    Ok(cfg.create_pool(Some(Runtime::Tokio1), NoTls)?)
}

async fn reset_table(client: &Client, rows: u64) -> Res<()> {
    client.batch_execute(PG.drop).await?;
    client.batch_execute(PG.create).await?;
    if rows > 0 {
        client
            .batch_execute(&format!("{}{rows}{}", PG.head, PG.tail))
            .await?;
    }
    Ok(())
}

async fn reset_rich_table(client: &Client, rows: u64) -> Res<()> {
    client.batch_execute(PG.rich_drop).await?;
    client.batch_execute(PG.rich_create).await?;
    if rows > 0 {
        client
            .batch_execute(&format!("{}{rows}{}", PG.rich_head, PG.rich_tail))
            .await?;
    }
    Ok(())
}

async fn count(client: &Client) -> Res<u64> {
    let row = client
        .query_one("SELECT COUNT(*) FROM crux_remote_bench", &[])
        .await?;
    let c: i64 = row.get(0);
    Ok(c as u64)
}

async fn insert_bulk(url: &str, n: u64) -> Res<()> {
    let mut client = connect_pg(url).await?;
    reset_table(&client, 0).await?;
    let (texts, blobs) = (texts(), blobs());
    let t0 = Instant::now();
    {
        let tx = client.transaction().await?;
        let st = tx
            .prepare("INSERT INTO crux_remote_bench (id, i, s, r, b) VALUES ($1, $2, $3, $4, $5)")
            .await?;
        for k in 1..=n {
            let m = (k % 16) as usize;
            let (id, i, r) = (k as i64, (k * 7) as i64, k as f64 * 0.5);
            let s: &str = &texts[m];
            let b: &[u8] = &blobs[m];
            tx.execute(&st, &[&id, &i, &s, &r, &b]).await?;
        }
        tx.commit().await?;
    }
    let ns = t0.elapsed().as_nanos();
    report("insert_bulk", n, ns, count(&client).await?);
    Ok(())
}

async fn insert_batch(url: &str, n: u64) -> Res<()> {
    let mut client = connect_pg(url).await?;
    reset_table(&client, 0).await?;
    let (texts, blobs) = (texts(), blobs());
    let t0 = Instant::now();
    {
        let tx = client.transaction().await?;
        let full_sql = multi_insert_sql_pg(INSERT_BATCH_CHUNK_PG_MYSQL);
        let full_st = tx.prepare(&full_sql).await?;
        let mut start = 1u64;
        while start <= n {
            let take = ((n - start + 1) as usize).min(INSERT_BATCH_CHUNK_PG_MYSQL);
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
            let mut params: Vec<&(dyn ToSql + Sync)> = Vec::with_capacity(take * 5);
            for off in 0..take {
                let m = ms[off];
                params.push(&ids[off]);
                params.push(&is[off]);
                params.push(&texts[m]);
                params.push(&rs[off]);
                params.push(&blobs[m]);
            }
            if take == INSERT_BATCH_CHUNK_PG_MYSQL {
                tx.execute(&full_st, &params).await?;
            } else {
                let tail_sql = multi_insert_sql_pg(take);
                tx.execute(&tail_sql, &params).await?;
            }
            start += take as u64;
        }
        tx.commit().await?;
    }
    let ns = t0.elapsed().as_nanos();
    report("insert_batch", n, ns, count(&client).await?);
    Ok(())
}

async fn bulk(url: &str, n: u64) -> Res<()> {
    let mut client = connect_pg(url).await?;
    reset_table(&client, 0).await?;
    let (texts, blobs) = (texts(), blobs());
    let mut rows = Vec::with_capacity(n as usize);
    for k in 1..=n {
        let m = (k % 16) as usize;
        rows.push(Rec {
            id: k as i64,
            i: (k * 7) as i64,
            s: texts[m].clone(),
            r: k as f64 * 0.5,
            b: blobs[m].clone(),
        });
    }
    let t0 = Instant::now();
    {
        let tx = client.transaction().await?;
        let sink = tx
            .copy_in("COPY crux_remote_bench (id, i, s, r, b) FROM STDIN BINARY")
            .await?;
        let writer = BinaryCopyInWriter::new(
            sink,
            &[Type::INT8, Type::INT8, Type::VARCHAR, Type::FLOAT8, Type::BYTEA],
        );
        futures::pin_mut!(writer);
        for row in &rows {
            writer
                .as_mut()
                .write(&[&row.id, &row.i, &row.s, &row.r, &row.b])
                .await?;
        }
        writer.finish().await?;
        tx.commit().await?;
    }
    let ns = t0.elapsed().as_nanos();
    report("bulk", n, ns, count(&client).await?);
    Ok(())
}

async fn batch(url: &str, n: u64) -> Res<()> {
    let client = connect_pg(url).await?;
    reset_table(&client, 0).await?;
    let (texts, blobs) = (texts(), blobs());
    let total_pairs = n / 2;
    let begin_st = client.prepare("BEGIN").await?;
    let ins_st = client
        .prepare("INSERT INTO crux_remote_bench (id, i, s, r, b) VALUES ($1, $2, $3, $4, $5)")
        .await?;
    let sel_st = client
        .prepare("SELECT i, s, r, b FROM crux_remote_bench WHERE id = $1")
        .await?;
    let commit_st = client.prepare("COMMIT").await?;
    let mut check = 0u64;
    let t0 = Instant::now();
    let mut done = 0u64;
    while done < total_pairs {
        let chunk = (total_pairs - done).min(BATCH_PAIRS);
        let mut ids = Vec::with_capacity(chunk as usize);
        let mut is = Vec::with_capacity(chunk as usize);
        let mut rs = Vec::with_capacity(chunk as usize);
        let mut ms = Vec::with_capacity(chunk as usize);
        for k in 0..chunk {
            let id = (done + k + 1) as i64;
            ids.push(id);
            is.push(id * 7);
            rs.push(id as f64 * 0.5);
            ms.push(((done + k + 1) % 16) as usize);
        }
        let mut ins_params: Vec<[&(dyn ToSql + Sync); 5]> = Vec::with_capacity(chunk as usize);
        let mut sel_params: Vec<[&(dyn ToSql + Sync); 1]> = Vec::with_capacity(chunk as usize);
        for idx in 0..(chunk as usize) {
            let m = ms[idx];
            ins_params.push([&ids[idx], &is[idx], &texts[m], &rs[idx], &blobs[m]]);
            sel_params.push([&ids[idx]]);
        }
        fn exec_none(_: u64) -> Option<tokio_postgres::Row> {
            None
        }
        let mut futs = Vec::with_capacity((chunk as usize) * 2 + 2);
        futs.push(Either::Left(client.execute(&begin_st, &[]).map_ok(exec_none as fn(u64) -> Option<tokio_postgres::Row>)));
        for idx in 0..(chunk as usize) {
            futs.push(Either::Left(
                client.execute(&ins_st, &ins_params[idx]).map_ok(exec_none as fn(u64) -> Option<tokio_postgres::Row>),
            ));
        }
        for idx in 0..(chunk as usize) {
            futs.push(Either::Right(
                client.query_one(&sel_st, &sel_params[idx]).map_ok(Some),
            ));
        }
        futs.push(Either::Left(client.execute(&commit_st, &[]).map_ok(exec_none as fn(u64) -> Option<tokio_postgres::Row>)));
        let results = try_join_all(futs).await?;
        for maybe_row in results {
            if let Some(row) = maybe_row {
                let i: i64 = row.get(0);
                let s: &str = row.get(1);
                let r: f64 = row.get(2);
                let b: &[u8] = row.get(3);
                check = check
                    .wrapping_add(i as u64)
                    .wrapping_add(s.len() as u64)
                    .wrapping_add(r as u64)
                    .wrapping_add(b.len() as u64);
            }
        }
        done += chunk;
    }
    let ns = t0.elapsed().as_nanos();
    report("batch", total_pairs * 2, ns, check);
    Ok(())
}

async fn select_pk(url: &str, n: u64, rows: u64) -> Res<()> {
    let client = connect_pg(url).await?;
    reset_table(&client, rows).await?;
    let mut check = 0u64;
    let t0 = Instant::now();
    let st = client
        .prepare("SELECT i, s, r, b FROM crux_remote_bench WHERE id = $1")
        .await?;
    for op in 0..n {
        let id = pk_of(op, rows);
        let row = client.query_one(&st, &[&id]).await?;
        let i: i64 = row.get(0);
        let s: &str = row.get(1);
        let r: f64 = row.get(2);
        let b: &[u8] = row.get(3);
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
    let client = connect_pg(url).await?;
    reset_table(&client, rows).await?;
    let mut out = Vec::with_capacity(rows as usize);
    let t0 = Instant::now();
    let st = client
        .prepare("SELECT id, i, s, r, b FROM crux_remote_bench")
        .await?;
    let qrows = client.query(&st, &[]).await?;
    for row in qrows {
        out.push(Rec {
            id: row.get(0),
            i: row.get(1),
            s: row.get(2),
            r: row.get(3),
            b: row.get(4),
        });
    }
    let ns = t0.elapsed().as_nanos();
    let check = out.iter().fold(0u64, |acc, r| acc.wrapping_add(rec_check(r)));
    report("scan", out.len() as u64, ns, check);
    Ok(())
}

async fn scan_rich(url: &str, rows: u64) -> Res<()> {
    let client = connect_pg(url).await?;
    reset_rich_table(&client, rows).await?;
    let mut out = Vec::with_capacity(rows as usize);
    let t0 = Instant::now();
    let st = client
        .prepare("SELECT id, b_flag, i32_val, i64_val, f64_val, dec_val, d_val, ts_val, u_val, bin_val FROM crux_remote_rich")
        .await?;
    let qrows = client.query(&st, &[]).await?;
    for row in qrows {
        out.push(RichRec {
            id: row.get(0),
            b_flag: row.get(1),
            i32_val: row.get(2),
            i64_val: row.get(3),
            f64_val: row.get(4),
            dec_val: row.get::<_, Option<Decimal>>(5),
            d_val: row.get::<_, Option<NaiveDate>>(6),
            ts_val: row.get::<_, Option<NaiveDateTime>>(7),
            u_val: row.get::<_, Option<Uuid>>(8),
            bin_val: row.get::<_, Option<Vec<u8>>>(9),
        });
    }
    let ns = t0.elapsed().as_nanos();
    let check = out.iter().fold(0u64, |acc, r| acc.wrapping_add(rich_check(r)));
    report("scan_rich", out.len() as u64, ns, check);
    Ok(())
}

async fn run_pooled_tasks(
    pool: deadpool_postgres::Pool,
    n_tasks: u64,
    per: u64,
    rows: u64,
) -> Res<u64> {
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
                let client = p.get().await.map_err(|e| e.to_string())?;
                let st = client
                    .prepare_cached("SELECT i, s, r, b FROM crux_remote_bench WHERE id = $1")
                    .await
                    .map_err(|e| e.to_string())?;
                let row = client
                    .query_one(&st, &[&id])
                    .await
                    .map_err(|e| e.to_string())?;
                let i: i64 = row.get(0);
                let s: &str = row.get(1);
                let r: f64 = row.get(2);
                let b: &[u8] = row.get(3);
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

async fn warm_pool(pool: &deadpool_postgres::Pool, count: usize) -> Res<()> {
    let mut held = Vec::with_capacity(count);
    for _ in 0..count {
        held.push(pool.get().await?);
    }
    Ok(())
}

async fn pool_read(url: &str, n: u64, rows: u64, threads: u64) -> Res<()> {
    {
        let client = connect_pg(url).await?;
        reset_table(&client, rows).await?;
    }
    let pool = make_pool(url, threads as usize)?;
    warm_pool(&pool, threads as usize).await?;
    let per = n / threads;
    let t0 = Instant::now();
    let check = run_pooled_tasks(pool, threads, per, rows).await?;
    let ns = t0.elapsed().as_nanos();
    report("pool_read", per * threads, ns, check);
    Ok(())
}

async fn concurrent(url: &str, n: u64, rows: u64, concurrency: u64) -> Res<()> {
    {
        let client = connect_pg(url).await?;
        reset_table(&client, rows).await?;
    }
    let pool_size = (concurrency as usize).clamp(1, POOL_CONNS_CONCURRENT);
    let pool = make_pool(url, pool_size)?;
    warm_pool(&pool, pool_size).await?;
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
                    "insert_batch" => insert_batch(&url, n).await,
                    "bulk" => bulk(&url, n).await,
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
