use bb8::Pool;
use bb8_tiberius::ConnectionManager;
use chrono::{NaiveDate, NaiveDateTime};
use rust_decimal::Decimal;
use sql_remote_bench::common::{
    blobs, ddl, multi_insert_sql_at, pk_of, rec_check, report, rich_check, texts,
    BATCH_PAIRS, INSERT_BATCH_CHUNK_MSSQL, POOL_CONNS_CONCURRENT, Rec, Res, RichRec,
};
use std::sync::Arc;
use std::time::Instant;
use tiberius::{AuthMethod, Client, Config, EncryptionLevel, IntoRow, ToSql};
use tokio::net::TcpStream;
use tokio_util::compat::{Compat, TokioAsyncWriteCompatExt};
use uuid::Uuid;

type TClient = Client<Compat<TcpStream>>;

fn parse_mssql_url(raw_url: &str) -> Res<Config> {
    let rest = raw_url
        .strip_prefix("sqlserver://")
        .ok_or("expected sqlserver:// URL")?;
    let (auth_host, query) = match rest.split_once('?') {
        Some((a, q)) => (a, q),
        None => (rest, ""),
    };
    let (creds, host_port) = match auth_host.rsplit_once('@') {
        Some((c, h)) => (c, h),
        None => return Err("missing credentials in sqlserver:// URL".into()),
    };
    let (user, pass) = match creds.split_once(':') {
        Some((u, p)) => (u, p),
        None => (creds, ""),
    };
    let (host_only, db_path) = match host_port.split_once('/') {
        Some((h, d)) => (h, d),
        None => (host_port, ""),
    };
    let (host, port) = match host_only.rsplit_once(':') {
        Some((h, p)) => (h, p.parse::<u16>()?),
        None => (host_only, 1433u16),
    };

    let mut cfg = Config::new();
    cfg.host(host);
    cfg.port(port);
    if !db_path.is_empty() {
        cfg.database(db_path);
    }
    cfg.authentication(AuthMethod::sql_server(user, pass));
    cfg.encryption(EncryptionLevel::Required);

    let mut ca_path: Option<String> = std::env::var("SQL_BENCH_CA")
        .ok()
        .filter(|s| !s.is_empty());
    let mut trust_cert = false;

    for pair in query.split('&') {
        if pair.is_empty() {
            continue;
        }
        let (k, v) = match pair.split_once('=') {
            Some((k, v)) => (k, v),
            None => (pair, ""),
        };
        match k.to_ascii_lowercase().as_str() {
            "database" => {
                if !v.is_empty() {
                    cfg.database(v);
                }
            }
            "ssl-ca" | "ssl_ca" | "certificate" => {
                if !v.is_empty() {
                    ca_path = Some(v.to_string());
                }
            }
            "trustservercertificate" => {
                if matches!(v.to_ascii_lowercase().as_str(), "true" | "yes" | "1") {
                    trust_cert = true;
                }
            }
            "encrypt" => {
                if matches!(v.to_ascii_lowercase().as_str(), "false" | "disable" | "no" | "0") {
                    cfg.encryption(EncryptionLevel::Off);
                } else {
                    cfg.encryption(EncryptionLevel::Required);
                }
            }
            _ => {}
        }
    }

    if let Some(ca) = ca_path {
        cfg.trust_cert_ca(ca);
    } else if trust_cert {
        cfg.trust_cert();
    }
    Ok(cfg)
}

async fn connect_mssql(url: &str) -> Res<TClient> {
    let cfg = parse_mssql_url(url)?;
    let tcp = TcpStream::connect(cfg.get_addr()).await?;
    tcp.set_nodelay(true)?;
    Ok(Client::connect(cfg, tcp.compat_write()).await?)
}

async fn reset_table(client: &mut TClient, rows: u64) -> Res<()> {
    let d = ddl();
    client.execute(d.drop, &[]).await?;
    client.execute(d.create, &[]).await?;
    if rows > 0 {
        let sql = format!("{}{}{}", d.head, rows, d.tail);
        client.execute(sql, &[]).await?;
    }
    Ok(())
}

async fn reset_rich_table(client: &mut TClient, rows: u64) -> Res<()> {
    let d = ddl();
    client.execute(d.rich_drop, &[]).await?;
    client.execute(d.rich_create, &[]).await?;
    if rows > 0 {
        let sql = format!("{}{}{}", d.rich_head, rows, d.rich_tail);
        client.execute(sql, &[]).await?;
    }
    Ok(())
}

async fn count(client: &mut TClient) -> Res<u64> {
    let row = client
        .query("SELECT CAST(COUNT(*) AS BIGINT) FROM crux_remote_bench", &[])
        .await?
        .into_row()
        .await?
        .ok_or("count returned no row")?;
    let c: i64 = row.get(0).ok_or("missing count")?;
    Ok(c as u64)
}

async fn insert_bulk(url: &str, n: u64) -> Res<()> {
    let mut client = connect_mssql(url).await?;
    reset_table(&mut client, 0).await?;
    let (texts, blobs) = (texts(), blobs());
    let sql = "INSERT INTO crux_remote_bench (id, i, s, r, b) VALUES (@P1, @P2, @P3, @P4, @P5)";
    let t0 = Instant::now();
    client.begin_transaction().await?;
    for k in 0..n {
        let id = (k + 1) as i64;
        let i_val = id * 7;
        let m = ((k + 1) % 16) as usize;
        let r_val = (id as f64) * 0.5;
        let s_val = texts[m].as_str();
        let b_val = blobs[m].as_slice();
        client
            .execute(sql, &[&id, &i_val, &s_val, &r_val, &b_val])
            .await?;
    }
    client.commit_transaction().await?;
    let ns = t0.elapsed().as_nanos();
    report("insert_bulk", n, ns, count(&mut client).await?);
    Ok(())
}

async fn insert_batch(url: &str, n: u64) -> Res<()> {
    let mut client = connect_mssql(url).await?;
    reset_table(&mut client, 0).await?;
    let (texts, blobs) = (texts(), blobs());
    let chunk = INSERT_BATCH_CHUNK_MSSQL;
    let full_sql = multi_insert_sql_at(chunk);
    let t0 = Instant::now();
    client.begin_transaction().await?;
    let mut done = 0usize;
    let total = n as usize;
    while done < total {
        let cur = (total - done).min(chunk);
        let sql_owned;
        let sql = if cur == chunk {
            full_sql.as_str()
        } else {
            sql_owned = multi_insert_sql_at(cur);
            sql_owned.as_str()
        };
        let mut ids = Vec::with_capacity(cur);
        let mut is = Vec::with_capacity(cur);
        let mut rs = Vec::with_capacity(cur);
        let mut ms = Vec::with_capacity(cur);
        for k in 0..cur {
            let id = (done + k + 1) as i64;
            ids.push(id);
            is.push(id * 7);
            rs.push((id as f64) * 0.5);
            ms.push((done + k + 1) % 16);
        }
        let mut params: Vec<&dyn ToSql> = Vec::with_capacity(cur * 5);
        for k in 0..cur {
            let m = ms[k];
            params.push(&ids[k]);
            params.push(&is[k]);
            params.push(&texts[m]);
            params.push(&rs[k]);
            params.push(&blobs[m]);
        }
        client.execute(sql, &params).await?;
        done += cur;
    }
    client.commit_transaction().await?;
    let ns = t0.elapsed().as_nanos();
    report("insert_batch", n, ns, count(&mut client).await?);
    Ok(())
}

async fn bulk(url: &str, n: u64) -> Res<()> {
    let mut client = connect_mssql(url).await?;
    reset_table(&mut client, 0).await?;
    let (texts, blobs) = (texts(), blobs());
    let t0 = Instant::now();
    client.begin_transaction().await?;
    {
        let mut req = client.bulk_insert("crux_remote_bench").await?;
        for k in 0..n {
            let id = (k + 1) as i64;
            let i_val = id * 7;
            let m = ((k + 1) % 16) as usize;
            let r_val = (id as f64) * 0.5;
            req.send(
                (
                    id,
                    i_val,
                    texts[m].as_str(),
                    r_val,
                    blobs[m].as_slice(),
                )
                    .into_row(),
            )
            .await?;
        }
        req.finalize().await?;
    }
    client.commit_transaction().await?;
    let ns = t0.elapsed().as_nanos();
    report("bulk", n, ns, count(&mut client).await?);
    Ok(())
}

async fn batch(url: &str, n: u64) -> Res<()> {
    let mut client = connect_mssql(url).await?;
    reset_table(&mut client, 0).await?;
    let (texts, blobs) = (texts(), blobs());
    let total_pairs = n / 2;
    let ins_sql = "INSERT INTO crux_remote_bench (id, i, s, r, b) VALUES (@P1, @P2, @P3, @P4, @P5)";
    let sel_sql = "SELECT i, s, r, b FROM crux_remote_bench WHERE id = @P1";
    let mut check = 0u64;
    let t0 = Instant::now();
    let mut done = 0u64;
    while done < total_pairs {
        let chunk = (total_pairs - done).min(BATCH_PAIRS);
        client.begin_transaction().await?;
        for k in 0..chunk {
            let id = (done + k + 1) as i64;
            let i_val = id * 7;
            let m = ((done + k + 1) % 16) as usize;
            let r_val = (id as f64) * 0.5;
            let s_val = texts[m].as_str();
            let b_val = blobs[m].as_slice();
            client
                .execute(ins_sql, &[&id, &i_val, &s_val, &r_val, &b_val])
                .await?;
        }
        for k in 0..chunk {
            let id = (done + k + 1) as i64;
            let row = client
                .query(sel_sql, &[&id])
                .await?
                .into_row()
                .await?
                .ok_or("batch select returned no row")?;
            let i_val: i64 = row.get(0).ok_or("missing i")?;
            let s_val: &str = row.get(1).ok_or("missing s")?;
            let r_val: f64 = row.get(2).ok_or("missing r")?;
            let b_val: &[u8] = row.get(3).ok_or("missing b")?;
            check = check
                .wrapping_add(i_val as u64)
                .wrapping_add(s_val.len() as u64)
                .wrapping_add(r_val as u64)
                .wrapping_add(b_val.len() as u64);
        }
        client.commit_transaction().await?;
        done += chunk;
    }
    let ns = t0.elapsed().as_nanos();
    report("batch", total_pairs * 2, ns, check);
    Ok(())
}

async fn select_pk(url: &str, n: u64, rows: u64) -> Res<()> {
    let mut client = connect_mssql(url).await?;
    reset_table(&mut client, rows).await?;
    let sql = "SELECT i, s, r, b FROM crux_remote_bench WHERE id = @P1";
    let mut check = 0u64;
    let t0 = Instant::now();
    for op in 0..n {
        let id = pk_of(op, rows);
        let row = client
            .query(sql, &[&id])
            .await?
            .into_row()
            .await?
            .ok_or("select_pk returned no row")?;
        let i_val: i64 = row.get(0).ok_or("missing i")?;
        let s_val: &str = row.get(1).ok_or("missing s")?;
        let r_val: f64 = row.get(2).ok_or("missing r")?;
        let b_val: &[u8] = row.get(3).ok_or("missing b")?;
        check = check
            .wrapping_add(i_val as u64)
            .wrapping_add(s_val.len() as u64)
            .wrapping_add(r_val as u64)
            .wrapping_add(b_val.len() as u64);
    }
    let ns = t0.elapsed().as_nanos();
    report("select_pk", n, ns, check);
    Ok(())
}

async fn scan(url: &str, rows: u64) -> Res<()> {
    let mut client = connect_mssql(url).await?;
    reset_table(&mut client, rows).await?;
    let mut out: Vec<Rec> = Vec::with_capacity(rows as usize);
    let t0 = Instant::now();
    {
        let result = client
            .query("SELECT id, i, s, r, b FROM crux_remote_bench", &[])
            .await?
            .into_first_result()
            .await?;
        for row in result {
            let id: i64 = row.get(0).ok_or("missing id")?;
            let i_val: i64 = row.get(1).ok_or("missing i")?;
            let s_val: &str = row.get(2).ok_or("missing s")?;
            let r_val: f64 = row.get(3).ok_or("missing r")?;
            let b_val: &[u8] = row.get(4).ok_or("missing b")?;
            out.push(Rec {
                id,
                i: i_val,
                s: s_val.to_string(),
                r: r_val,
                b: b_val.to_vec(),
            });
        }
    }
    let ns = t0.elapsed().as_nanos();
    let check = out.iter().fold(0u64, |acc, r| acc.wrapping_add(rec_check(r)));
    report("scan", out.len() as u64, ns, check);
    Ok(())
}

async fn scan_rich(url: &str, rows: u64) -> Res<()> {
    let mut client = connect_mssql(url).await?;
    reset_rich_table(&mut client, rows).await?;
    let mut out: Vec<RichRec> = Vec::with_capacity(rows as usize);
    let t0 = Instant::now();
    {
        let result = client
            .query(
                "SELECT id, b_flag, i32_val, i64_val, f64_val, dec_val, d_val, ts_val, u_val, bin_val FROM crux_remote_rich",
                &[],
            )
            .await?
            .into_first_result()
            .await?;
        for row in result {
            let id: i64 = row.get(0).ok_or("missing id")?;
            let b_flag: bool = row.get(1).ok_or("missing b_flag")?;
            let i32_val: i32 = row.get(2).ok_or("missing i32_val")?;
            let i64_val: i64 = row.get(3).ok_or("missing i64_val")?;
            let f64_val: f64 = row.get(4).ok_or("missing f64_val")?;
            let dec_val: Option<Decimal> = row.get(5);
            let d_val: Option<NaiveDate> = row.get(6);
            let ts_val: Option<NaiveDateTime> = row.get(7);
            let u_val: Option<Uuid> = row.get(8);
            let bin_val: Option<Vec<u8>> = row.get::<&[u8], _>(9).map(|b| b.to_vec());
            out.push(RichRec {
                id,
                b_flag,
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
    let ns = t0.elapsed().as_nanos();
    let check = out.iter().fold(0u64, |acc, r| acc.wrapping_add(rich_check(r)));
    report("scan_rich", out.len() as u64, ns, check);
    Ok(())
}

async fn make_pool(url: &str, max_size: usize) -> Res<Pool<ConnectionManager>> {
    let cfg = parse_mssql_url(url)?;
    let mgr = ConnectionManager::new(cfg);
    Ok(Pool::builder()
        .max_size(max_size as u32)
        .min_idle(Some(max_size as u32))
        .build(mgr)
        .await?)
}

async fn warm_pool(pool: &Pool<ConnectionManager>, count: usize) -> Res<()> {
    let mut held = Vec::with_capacity(count);
    for _ in 0..count {
        held.push(pool.get().await?);
    }
    Ok(())
}

async fn run_pooled_tasks(
    pool: Pool<ConnectionManager>,
    tasks: u64,
    per: u64,
    rows: u64,
) -> Res<u64> {
    let pool = Arc::new(pool);
    let mut handles = Vec::with_capacity(tasks as usize);
    for tid in 0..tasks {
        let p = Arc::clone(&pool);
        handles.push(tokio::spawn(async move {
            let mut check = 0u64;
            for op in 0..per {
                let id = pk_of(
                    op.wrapping_mul(31).wrapping_add(tid.wrapping_mul(1000003)),
                    rows,
                );
                let mut client = p.get().await.map_err(|e| e.to_string())?;
                let row = client
                    .query(
                        "SELECT i, s, r, b FROM crux_remote_bench WHERE id = @P1",
                        &[&id],
                    )
                    .await
                    .map_err(|e| e.to_string())?
                    .into_row()
                    .await
                    .map_err(|e| e.to_string())?
                    .ok_or_else(|| "pool_read returned no row".to_string())?;
                let i_val: i64 = row.get(0).ok_or_else(|| "missing i".to_string())?;
                let s_val: &str = row.get(1).ok_or_else(|| "missing s".to_string())?;
                let r_val: f64 = row.get(2).ok_or_else(|| "missing r".to_string())?;
                let b_val: &[u8] = row.get(3).ok_or_else(|| "missing b".to_string())?;
                check = check
                    .wrapping_add(i_val as u64)
                    .wrapping_add(s_val.len() as u64)
                    .wrapping_add(r_val as u64)
                    .wrapping_add(b_val.len() as u64);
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
        let mut client = connect_mssql(url).await?;
        reset_table(&mut client, rows).await?;
    }
    let pool = make_pool(url, threads as usize).await?;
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
        let mut client = connect_mssql(url).await?;
        reset_table(&mut client, rows).await?;
    }
    let pool_size = (concurrency as usize).clamp(1, POOL_CONNS_CONCURRENT);
    let pool = make_pool(url, pool_size).await?;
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
            tokio::runtime::Builder::new_current_thread()
                .enable_all()
                .build()
                .expect("tokio current_thread runtime")
                .block_on(concurrent(&url, n, rows, threads))
        }
        "pool_read" => {
            if threads == 0 {
                std::process::exit(2);
            }
            tokio::runtime::Builder::new_multi_thread()
                .worker_threads(threads as usize)
                .enable_all()
                .build()
                .expect("tokio runtime")
                .block_on(pool_read(&url, n, rows, threads))
        }
        _ => tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .build()
            .expect("tokio runtime")
            .block_on(async {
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
            }),
    };
    if let Err(e) = res {
        eprintln!("rust_mssql error: {e}");
        std::process::exit(1);
    }
}
