#![allow(dead_code)]

use chrono::{Datelike, NaiveDate, NaiveDateTime, Timelike};
use rust_decimal::Decimal;
use uuid::Uuid;

pub type Res<T> = Result<T, Box<dyn std::error::Error + Send + Sync>>;

pub const TEXT_COUNT: usize = 16;
pub const INSERT_BATCH_CHUNK_PG_MYSQL: usize = 1000;
pub const INSERT_BATCH_CHUNK_MSSQL: usize = 400;
pub const BULK_MYSQL_CHUNK: usize = 2000;
pub const BATCH_PAIRS: u64 = 25;
pub const POOL_CONNS_CONCURRENT: usize = 32;

pub fn insert_batch_chunk() -> usize {
    match std::env::var("SQL_BENCH_DIALECT").as_deref() {
        Ok("postgres") | Ok("mysql") => INSERT_BATCH_CHUNK_PG_MYSQL,
        _ => INSERT_BATCH_CHUNK_MSSQL,
    }
}

pub struct Ddl {
    pub drop: &'static str,
    pub create: &'static str,
    pub pre: Option<&'static str>,
    pub head: &'static str,
    pub tail: &'static str,
    pub rich_drop: &'static str,
    pub rich_create: &'static str,
    pub rich_head: &'static str,
    pub rich_tail: &'static str,
}

pub const MSSQL: Ddl = Ddl {
    drop: "IF OBJECT_ID(N'crux_remote_bench', N'U') IS NOT NULL DROP TABLE crux_remote_bench",
    create: "CREATE TABLE crux_remote_bench (id BIGINT NOT NULL PRIMARY KEY, i BIGINT NOT NULL, s NVARCHAR(64) NOT NULL, r FLOAT NOT NULL, b VARBINARY(32) NOT NULL)",
    pre: None,
    head: "INSERT INTO crux_remote_bench (id, i, s, r, b) SELECT n, n * 7, CONCAT(N'sqlbench-text-payload-', RIGHT(CONCAT('0', n % 16), 2)), n * 0.5, CAST(REPLICATE(CHAR(65 + n % 16), 32) AS VARBINARY(32)) FROM (SELECT TOP (",
    tail: ") ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS n FROM sys.all_objects a CROSS JOIN sys.all_objects b) x",
    rich_drop: "IF OBJECT_ID(N'crux_remote_rich', N'U') IS NOT NULL DROP TABLE crux_remote_rich",
    rich_create: "CREATE TABLE crux_remote_rich (id BIGINT NOT NULL PRIMARY KEY, b_flag BIT NOT NULL, i32_val INT NOT NULL, i64_val BIGINT NOT NULL, f64_val FLOAT NOT NULL, dec_val DECIMAL(18,4) NULL, d_val DATE NULL, ts_val DATETIME2(6) NULL, u_val UNIQUEIDENTIFIER NULL, bin_val VARBINARY(32) NULL)",
    rich_head: "INSERT INTO crux_remote_rich (id, b_flag, i32_val, i64_val, f64_val, dec_val, d_val, ts_val, u_val, bin_val) SELECT n, CASE WHEN n % 2 = 0 THEN CAST(1 AS BIT) ELSE CAST(0 AS BIT) END, CAST(n * 3 - 500 AS INT), n * 7, n * 0.5, CASE WHEN n % 5 = 0 THEN NULL ELSE CAST(100000 + (n % 997) + 0.1234 AS DECIMAL(18,4)) END, CASE WHEN n % 7 = 0 THEN NULL ELSE DATEADD(day, CAST(n % 365 AS INT), CAST('2024-01-01' AS DATE)) END, CASE WHEN n % 11 = 0 THEN NULL ELSE DATEADD(second, CAST(n % 60 AS INT), CAST('2024-06-15 12:30:00.123456' AS DATETIME2(6))) END, CASE WHEN n % 13 = 0 THEN NULL ELSE CAST(CONCAT('6f9619ff-8b86-d011-b42d-00c04fc964', RIGHT(CONCAT('0', FORMAT(n % 16, 'x')), 2)) AS UNIQUEIDENTIFIER) END, CASE WHEN n % 17 = 0 THEN NULL ELSE CAST(REPLICATE(CHAR(65 + n % 16), 32) AS VARBINARY(32)) END FROM (SELECT TOP (",
    rich_tail: ") ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS n FROM sys.all_objects a CROSS JOIN sys.all_objects b) x",
};

pub const PG: Ddl = Ddl {
    drop: "DROP TABLE IF EXISTS crux_remote_bench",
    create: "CREATE TABLE crux_remote_bench (id BIGINT NOT NULL PRIMARY KEY, i BIGINT NOT NULL, s VARCHAR(64) NOT NULL, r DOUBLE PRECISION NOT NULL, b BYTEA NOT NULL)",
    pre: None,
    head: "INSERT INTO crux_remote_bench (id, i, s, r, b) SELECT n, n * 7, 'sqlbench-text-payload-' || LPAD((n % 16)::text, 2, '0'), n * 0.5, decode(repeat(chr(65 + (n % 16)::int), 32), 'escape') FROM generate_series(1, ",
    tail: ") AS g(n)",
    rich_drop: "DROP TABLE IF EXISTS crux_remote_rich",
    rich_create: "CREATE TABLE crux_remote_rich (id BIGINT NOT NULL PRIMARY KEY, b_flag BOOLEAN NOT NULL, i32_val INTEGER NOT NULL, i64_val BIGINT NOT NULL, f64_val DOUBLE PRECISION NOT NULL, dec_val NUMERIC(18,4) NULL, d_val DATE NULL, ts_val TIMESTAMP(6) NULL, u_val UUID NULL, bin_val BYTEA NULL)",
    rich_head: "INSERT INTO crux_remote_rich (id, b_flag, i32_val, i64_val, f64_val, dec_val, d_val, ts_val, u_val, bin_val) SELECT n, (n % 2 = 0), (n * 3 - 500)::int, n * 7, n * 0.5, CASE WHEN n % 5 = 0 THEN NULL ELSE CAST(100000 + (n % 997) + 0.1234 AS NUMERIC(18,4)) END, CASE WHEN n % 7 = 0 THEN NULL ELSE DATE '2024-01-01' + ((n % 365)::int) END, CASE WHEN n % 11 = 0 THEN NULL ELSE TIMESTAMP '2024-06-15 12:30:00.123456' + ((n % 60) * INTERVAL '1 second') END, CASE WHEN n % 13 = 0 THEN NULL ELSE ('6f9619ff-8b86-d011-b42d-00c04fc964' || LPAD(TO_HEX((n % 16)::int), 2, '0'))::uuid END, CASE WHEN n % 17 = 0 THEN NULL ELSE decode(repeat(chr(65 + (n % 16)::int), 32), 'escape') END FROM generate_series(1, ",
    rich_tail: ") AS g(n)",
};

pub const MYSQL: Ddl = Ddl {
    drop: "DROP TABLE IF EXISTS crux_remote_bench",
    create: "CREATE TABLE crux_remote_bench (id BIGINT NOT NULL PRIMARY KEY, i BIGINT NOT NULL, s VARCHAR(64) NOT NULL, r DOUBLE NOT NULL, b VARBINARY(32) NOT NULL)",
    pre: Some("SET SESSION cte_max_recursion_depth = 100000000"),
    head: "INSERT INTO crux_remote_bench (id, i, s, r, b) WITH RECURSIVE seq(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM seq WHERE n < ",
    tail: ") SELECT n, n * 7, CONCAT('sqlbench-text-payload-', LPAD(n % 16, 2, '0')), n * 0.5, CAST(REPEAT(CHAR(65 + n % 16), 32) AS BINARY(32)) FROM seq",
    rich_drop: "DROP TABLE IF EXISTS crux_remote_rich",
    rich_create: "CREATE TABLE crux_remote_rich (id BIGINT NOT NULL PRIMARY KEY, b_flag BOOLEAN NOT NULL, i32_val INT NOT NULL, i64_val BIGINT NOT NULL, f64_val DOUBLE NOT NULL, dec_val DECIMAL(18,4) NULL, d_val DATE NULL, ts_val DATETIME(6) NULL, u_val CHAR(36) NULL, bin_val VARBINARY(32) NULL)",
    rich_head: "INSERT INTO crux_remote_rich (id, b_flag, i32_val, i64_val, f64_val, dec_val, d_val, ts_val, u_val, bin_val) WITH RECURSIVE seq(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM seq WHERE n < ",
    rich_tail: ") SELECT n, (n % 2 = 0), (n * 3 - 500), n * 7, n * 0.5, CASE WHEN n % 5 = 0 THEN NULL ELSE CAST(100000 + (n % 997) + 0.1234 AS DECIMAL(18,4)) END, CASE WHEN n % 7 = 0 THEN NULL ELSE DATE_ADD('2024-01-01', INTERVAL (n % 365) DAY) END, CASE WHEN n % 11 = 0 THEN NULL ELSE DATE_ADD('2024-06-15 12:30:00.123456', INTERVAL (n % 60) SECOND) END, CASE WHEN n % 13 = 0 THEN NULL ELSE CONCAT('6f9619ff-8b86-d011-b42d-00c04fc964', LPAD(LOWER(HEX(n % 16)), 2, '0')) END, CASE WHEN n % 17 = 0 THEN NULL ELSE CAST(REPEAT(CHAR(65 + n % 16), 32) AS BINARY(32)) END FROM seq",
};

pub fn ddl() -> &'static Ddl {
    match std::env::var("SQL_BENCH_DIALECT").as_deref() {
        Ok("postgres") => &PG,
        Ok("mysql") => &MYSQL,
        _ => &MSSQL,
    }
}

pub struct Rec {
    pub id: i64,
    pub i: i64,
    pub s: String,
    pub r: f64,
    pub b: Vec<u8>,
}

pub struct RichRec {
    pub id: i64,
    pub b_flag: bool,
    pub i32_val: i32,
    pub i64_val: i64,
    pub f64_val: f64,
    pub dec_val: Option<Decimal>,
    pub d_val: Option<NaiveDate>,
    pub ts_val: Option<NaiveDateTime>,
    pub u_val: Option<Uuid>,
    pub bin_val: Option<Vec<u8>>,
}

pub fn texts() -> Vec<String> {
    (0..TEXT_COUNT)
        .map(|k| format!("sqlbench-text-payload-{:02}", k))
        .collect()
}

pub fn blobs() -> Vec<Vec<u8>> {
    (0..TEXT_COUNT)
        .map(|k| (0..32).map(|j| ((k * 16 + j) & 255) as u8).collect())
        .collect()
}

pub fn pk_of(op: u64, rows: u64) -> i64 {
    (op.wrapping_mul(2654435761) % rows + 1) as i64
}

pub fn report(w: &str, ops: u64, ns: u128, check: u64) {
    println!("ok workload={w} ops={ops} ns={ns} check={check}");
}

pub fn rec_check(r: &Rec) -> u64 {
    (r.id as u64)
        .wrapping_add(r.i as u64)
        .wrapping_add(r.s.len() as u64)
        .wrapping_add(r.r as u64)
        .wrapping_add(r.b.len() as u64)
}

pub fn rich_check(r: &RichRec) -> u64 {
    let mut c = (r.id as u64)
        .wrapping_add(if r.b_flag { 1 } else { 0 })
        .wrapping_add(((r.i32_val as i64) + 1000) as u64)
        .wrapping_add(r.i64_val as u64)
        .wrapping_add(r.f64_val as u64);
    if let Some(dec) = &r.dec_val {
        let s = dec.to_string();
        for b in s.as_bytes() {
            c = c.wrapping_add(*b as u64);
        }
    }
    if let Some(d) = &r.d_val {
        c = c
            .wrapping_add((d.year() as u64).wrapping_mul(512))
            .wrapping_add((d.month() as u64).wrapping_mul(32))
            .wrapping_add(d.day() as u64);
    }
    if let Some(ts) = &r.ts_val {
        c = c
            .wrapping_add((ts.year() as u64).wrapping_mul(512))
            .wrapping_add((ts.month() as u64).wrapping_mul(32))
            .wrapping_add(ts.day() as u64)
            .wrapping_add((ts.hour() as u64).wrapping_mul(3600))
            .wrapping_add((ts.minute() as u64).wrapping_mul(60))
            .wrapping_add(ts.second() as u64)
            .wrapping_add((ts.nanosecond() / 1000) as u64);
    }
    if let Some(u) = &r.u_val {
        let b = u.as_bytes();
        c = c.wrapping_add(b[0] as u64).wrapping_add(b[15] as u64);
    }
    if let Some(bin) = &r.bin_val {
        c = c.wrapping_add(bin.len() as u64);
    }
    c
}

pub fn multi_insert_sql_qmark(rows: usize) -> String {
    let mut sql = String::with_capacity(64 + rows * 16);
    sql.push_str("INSERT INTO crux_remote_bench (id, i, s, r, b) VALUES ");
    for idx in 0..rows {
        if idx > 0 {
            sql.push_str(", ");
        }
        sql.push_str("(?, ?, ?, ?, ?)");
    }
    sql
}

pub fn multi_insert_sql_pg(rows: usize) -> String {
    let mut sql = String::with_capacity(64 + rows * 28);
    sql.push_str("INSERT INTO crux_remote_bench (id, i, s, r, b) VALUES ");
    for idx in 0..rows {
        if idx > 0 {
            sql.push_str(", ");
        }
        let base = idx * 5;
        sql.push_str(&format!(
            "(${}, ${}, ${}, ${}, ${})",
            base + 1,
            base + 2,
            base + 3,
            base + 4,
            base + 5
        ));
    }
    sql
}

pub fn multi_insert_sql_at(rows: usize) -> String {
    let mut sql = String::with_capacity(64 + rows * 32);
    sql.push_str("INSERT INTO crux_remote_bench (id, i, s, r, b) VALUES ");
    for idx in 0..rows {
        if idx > 0 {
            sql.push_str(", ");
        }
        let base = idx * 5;
        sql.push_str(&format!(
            "(@P{}, @P{}, @P{}, @P{}, @P{})",
            base + 1,
            base + 2,
            base + 3,
            base + 4,
            base + 5
        ));
    }
    sql
}
