// Paired remote SQL bench twins for Go:
//   postgres : github.com/jackc/pgx/v5 + pgxpool
//   mysql    : database/sql + github.com/go-sql-driver/mysql
//   mssql    : database/sql + github.com/microsoft/go-mssqldb
//
// Usage: go_sql_remote <workload> <n> <setup_rows> <threads>
//   $SQL_BENCH_URL     = postgres://... | mysql://... | sqlserver://...
//   $SQL_BENCH_DIALECT = postgres | mysql | mssql
package main

import (
	"context"
	"database/sql"
	"fmt"
	"net/url"
	"os"
	"runtime"
	"strconv"
	"strings"
	"sync"
	"time"

	_ "github.com/go-sql-driver/mysql"
	"github.com/google/uuid"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgtype"
	"github.com/jackc/pgx/v5/pgxpool"
	mssql "github.com/microsoft/go-mssqldb"
	"github.com/shopspring/decimal"
)

const (
	insertBatchChunkPGMySQL = 1000
	insertBatchChunkMSSQL   = 400
	bulkMySQLChunk          = 2000
	batchPairs              = 25
	poolConnsConcurrent     = 32
)

type ddlSpec struct {
	drop, create, pre, head, tail                 string
	richDrop, richCreate, richHead, richTail      string
}

var pgDDL = ddlSpec{
	drop:       "DROP TABLE IF EXISTS crux_remote_bench",
	create:     "CREATE TABLE crux_remote_bench (id BIGINT NOT NULL PRIMARY KEY, i BIGINT NOT NULL, s VARCHAR(64) NOT NULL, r DOUBLE PRECISION NOT NULL, b BYTEA NOT NULL)",
	head:       "INSERT INTO crux_remote_bench (id, i, s, r, b) SELECT n, n * 7, 'sqlbench-text-payload-' || LPAD((n % 16)::text, 2, '0'), n * 0.5, decode(repeat(chr(65 + (n % 16)::int), 32), 'escape') FROM generate_series(1, ",
	tail:       ") AS g(n)",
	richDrop:   "DROP TABLE IF EXISTS crux_remote_rich",
	richCreate: "CREATE TABLE crux_remote_rich (id BIGINT NOT NULL PRIMARY KEY, b_flag BOOLEAN NOT NULL, i32_val INTEGER NOT NULL, i64_val BIGINT NOT NULL, f64_val DOUBLE PRECISION NOT NULL, dec_val NUMERIC(18,4) NULL, d_val DATE NULL, ts_val TIMESTAMP(6) NULL, u_val UUID NULL, bin_val BYTEA NULL)",
	richHead:   "INSERT INTO crux_remote_rich (id, b_flag, i32_val, i64_val, f64_val, dec_val, d_val, ts_val, u_val, bin_val) SELECT n, (n % 2 = 0), (n * 3 - 500)::int, n * 7, n * 0.5, CASE WHEN n % 5 = 0 THEN NULL ELSE CAST(100000 + (n % 997) + 0.1234 AS NUMERIC(18,4)) END, CASE WHEN n % 7 = 0 THEN NULL ELSE DATE '2024-01-01' + ((n % 365)::int) END, CASE WHEN n % 11 = 0 THEN NULL ELSE TIMESTAMP '2024-06-15 12:30:00.123456' + ((n % 60) * INTERVAL '1 second') END, CASE WHEN n % 13 = 0 THEN NULL ELSE ('6f9619ff-8b86-d011-b42d-00c04fc964' || LPAD(TO_HEX((n % 16)::int), 2, '0'))::uuid END, CASE WHEN n % 17 = 0 THEN NULL ELSE decode(repeat(chr(65 + (n % 16)::int), 32), 'escape') END FROM generate_series(1, ",
	richTail:   ") AS g(n)",
}

var mysqlDDL = ddlSpec{
	drop:       "DROP TABLE IF EXISTS crux_remote_bench",
	create:     "CREATE TABLE crux_remote_bench (id BIGINT NOT NULL PRIMARY KEY, i BIGINT NOT NULL, s VARCHAR(64) NOT NULL, r DOUBLE NOT NULL, b VARBINARY(32) NOT NULL)",
	pre:        "SET SESSION cte_max_recursion_depth = 100000000",
	head:       "INSERT INTO crux_remote_bench (id, i, s, r, b) WITH RECURSIVE seq(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM seq WHERE n < ",
	tail:       ") SELECT n, n * 7, CONCAT('sqlbench-text-payload-', LPAD(n % 16, 2, '0')), n * 0.5, CAST(REPEAT(CHAR(65 + n % 16), 32) AS BINARY(32)) FROM seq",
	richDrop:   "DROP TABLE IF EXISTS crux_remote_rich",
	richCreate: "CREATE TABLE crux_remote_rich (id BIGINT NOT NULL PRIMARY KEY, b_flag BOOLEAN NOT NULL, i32_val INT NOT NULL, i64_val BIGINT NOT NULL, f64_val DOUBLE NOT NULL, dec_val DECIMAL(18,4) NULL, d_val DATE NULL, ts_val DATETIME(6) NULL, u_val CHAR(36) NULL, bin_val VARBINARY(32) NULL)",
	richHead:   "INSERT INTO crux_remote_rich (id, b_flag, i32_val, i64_val, f64_val, dec_val, d_val, ts_val, u_val, bin_val) WITH RECURSIVE seq(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM seq WHERE n < ",
	richTail:   ") SELECT n, (n % 2 = 0), (n * 3 - 500), n * 7, n * 0.5, CASE WHEN n % 5 = 0 THEN NULL ELSE CAST(100000 + (n % 997) + 0.1234 AS DECIMAL(18,4)) END, CASE WHEN n % 7 = 0 THEN NULL ELSE DATE_ADD('2024-01-01', INTERVAL (n % 365) DAY) END, CASE WHEN n % 11 = 0 THEN NULL ELSE DATE_ADD('2024-06-15 12:30:00.123456', INTERVAL (n % 60) SECOND) END, CASE WHEN n % 13 = 0 THEN NULL ELSE CONCAT('6f9619ff-8b86-d011-b42d-00c04fc964', LPAD(LOWER(HEX(n % 16)), 2, '0')) END, CASE WHEN n % 17 = 0 THEN NULL ELSE CAST(REPEAT(CHAR(65 + n % 16), 32) AS BINARY(32)) END FROM seq",
}

var mssqlDDL = ddlSpec{
	drop:       "IF OBJECT_ID(N'crux_remote_bench', N'U') IS NOT NULL DROP TABLE crux_remote_bench",
	create:     "CREATE TABLE crux_remote_bench (id BIGINT NOT NULL PRIMARY KEY, i BIGINT NOT NULL, s NVARCHAR(64) NOT NULL, r FLOAT NOT NULL, b VARBINARY(32) NOT NULL)",
	head:       "INSERT INTO crux_remote_bench (id, i, s, r, b) SELECT n, n * 7, CONCAT(N'sqlbench-text-payload-', RIGHT(CONCAT('0', n % 16), 2)), n * 0.5, CAST(REPLICATE(CHAR(65 + n % 16), 32) AS VARBINARY(32)) FROM (SELECT TOP (",
	tail:       ") ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS n FROM sys.all_objects a CROSS JOIN sys.all_objects b) x",
	richDrop:   "IF OBJECT_ID(N'crux_remote_rich', N'U') IS NOT NULL DROP TABLE crux_remote_rich",
	richCreate: "CREATE TABLE crux_remote_rich (id BIGINT NOT NULL PRIMARY KEY, b_flag BIT NOT NULL, i32_val INT NOT NULL, i64_val BIGINT NOT NULL, f64_val FLOAT NOT NULL, dec_val DECIMAL(18,4) NULL, d_val DATE NULL, ts_val DATETIME2(6) NULL, u_val UNIQUEIDENTIFIER NULL, bin_val VARBINARY(32) NULL)",
	richHead:   "INSERT INTO crux_remote_rich (id, b_flag, i32_val, i64_val, f64_val, dec_val, d_val, ts_val, u_val, bin_val) SELECT n, CASE WHEN n % 2 = 0 THEN CAST(1 AS BIT) ELSE CAST(0 AS BIT) END, CAST(n * 3 - 500 AS INT), n * 7, n * 0.5, CASE WHEN n % 5 = 0 THEN NULL ELSE CAST(100000 + (n % 997) + 0.1234 AS DECIMAL(18,4)) END, CASE WHEN n % 7 = 0 THEN NULL ELSE DATEADD(day, CAST(n % 365 AS INT), CAST('2024-01-01' AS DATE)) END, CASE WHEN n % 11 = 0 THEN NULL ELSE DATEADD(second, CAST(n % 60 AS INT), CAST('2024-06-15 12:30:00.123456' AS DATETIME2(6))) END, CASE WHEN n % 13 = 0 THEN NULL ELSE CAST(CONCAT('6f9619ff-8b86-d011-b42d-00c04fc964', RIGHT(CONCAT('0', FORMAT(n % 16, 'x')), 2)) AS UNIQUEIDENTIFIER) END, CASE WHEN n % 17 = 0 THEN NULL ELSE CAST(REPLICATE(CHAR(65 + n % 16), 32) AS VARBINARY(32)) END FROM (SELECT TOP (",
	richTail:   ") ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS n FROM sys.all_objects a CROSS JOIN sys.all_objects b) x",
}

type rec struct {
	id, i int64
	s     string
	r     float64
	b     []byte
}

type richRec struct {
	id     int64
	bFlag  bool
	i32Val int32
	i64Val int64
	f64Val float64
	decStr *string
	dVal   *time.Time
	tsVal  *time.Time
	uBytes *[16]byte
	binVal []byte
}

func pkOf(op, rows uint64) int64 { return int64(op*2654435761%rows + 1) }

func report(w string, ops uint64, ns int64, check uint64) {
	fmt.Printf("ok workload=%s ops=%d ns=%d check=%d\n", w, ops, ns, check)
}

func makeData() ([]string, [][]byte) {
	texts := make([]string, 16)
	blobs := make([][]byte, 16)
	for k := 0; k < 16; k++ {
		texts[k] = fmt.Sprintf("sqlbench-text-payload-%02d", k)
		b := make([]byte, 32)
		for j := 0; j < 32; j++ {
			b[j] = byte((k*16 + j) & 255)
		}
		blobs[k] = b
	}
	return texts, blobs
}

func recCheck(r *rec) uint64 {
	return uint64(r.id) + uint64(r.i) + uint64(len(r.s)) + uint64(r.r) + uint64(len(r.b))
}

func richCheck(r *richRec) uint64 {
	var c uint64 = uint64(r.id)
	if r.bFlag {
		c++
	}
	c += uint64(int64(r.i32Val) + 1000)
	c += uint64(r.i64Val)
	c += uint64(r.f64Val)
	if r.decStr != nil {
		s := *r.decStr
		for i := 0; i < len(s); i++ {
			c += uint64(s[i])
		}
	}
	if r.dVal != nil {
		d := *r.dVal
		c += uint64(d.Year())*512 + uint64(d.Month())*32 + uint64(d.Day())
	}
	if r.tsVal != nil {
		ts := *r.tsVal
		c += uint64(ts.Year())*512 + uint64(ts.Month())*32 + uint64(ts.Day())
		c += uint64(ts.Hour())*3600 + uint64(ts.Minute())*60 + uint64(ts.Second()) + uint64(ts.Nanosecond()/1000)
	}
	if r.uBytes != nil {
		c += uint64(r.uBytes[0]) + uint64(r.uBytes[15])
	}
	if r.binVal != nil {
		c += uint64(len(r.binVal))
	}
	return c
}

func multiInsertSQL(rows int, dialect string) string {
	var b strings.Builder
	b.Grow(64 + rows*24)
	b.WriteString("INSERT INTO crux_remote_bench (id, i, s, r, b) VALUES ")
	for idx := 0; idx < rows; idx++ {
		if idx > 0 {
			b.WriteString(", ")
		}
		base := idx * 5
		switch dialect {
		case "postgres":
			fmt.Fprintf(&b, "($%d, $%d, $%d, $%d, $%d)", base+1, base+2, base+3, base+4, base+5)
		case "mssql":
			fmt.Fprintf(&b, "(@p%d, @p%d, @p%d, @p%d, @p%d)", base+1, base+2, base+3, base+4, base+5)
		default:
			b.WriteString("(?, ?, ?, ?, ?)")
		}
	}
	return b.String()
}

// -----------------------------------------------------------------------------
// PostgreSQL (pgx/v5 + pgxpool)
// -----------------------------------------------------------------------------

func pgReset(ctx context.Context, conn *pgx.Conn, rows uint64, rich bool) error {
	d := pgDDL
	if rich {
		if _, err := conn.Exec(ctx, d.richDrop); err != nil {
			return err
		}
		if _, err := conn.Exec(ctx, d.richCreate); err != nil {
			return err
		}
		if rows > 0 {
			if _, err := conn.Exec(ctx, d.richHead+strconv.FormatUint(rows, 10)+d.richTail); err != nil {
				return err
			}
		}
		return nil
	}
	if _, err := conn.Exec(ctx, d.drop); err != nil {
		return err
	}
	if _, err := conn.Exec(ctx, d.create); err != nil {
		return err
	}
	if rows > 0 {
		if _, err := conn.Exec(ctx, d.head+strconv.FormatUint(rows, 10)+d.tail); err != nil {
			return err
		}
	}
	return nil
}

func pgCount(ctx context.Context, conn *pgx.Conn) (uint64, error) {
	var c int64
	err := conn.QueryRow(ctx, "SELECT COUNT(*) FROM crux_remote_bench").Scan(&c)
	return uint64(c), err
}

func runPostgres(rawURL, workload string, n, rows, threads uint64) error {
	ctx := context.Background()
	switch workload {
	case "insert_bulk":
		conn, err := pgx.Connect(ctx, rawURL)
		if err != nil {
			return err
		}
		defer conn.Close(ctx)
		if err := pgReset(ctx, conn, 0, false); err != nil {
			return err
		}
		texts, blobs := makeData()
		t0 := time.Now()
		tx, err := conn.Begin(ctx)
		if err != nil {
			return err
		}
		for k := uint64(1); k <= n; k++ {
			m := k % 16
			if _, err := tx.Exec(ctx, "INSERT INTO crux_remote_bench (id, i, s, r, b) VALUES ($1, $2, $3, $4, $5)",
				int64(k), int64(k*7), texts[m], float64(k)*0.5, blobs[m]); err != nil {
				return err
			}
		}
		if err := tx.Commit(ctx); err != nil {
			return err
		}
		ns := time.Since(t0).Nanoseconds()
		c, err := pgCount(ctx, conn)
		if err != nil {
			return err
		}
		report("insert_bulk", n, ns, c)
		return nil

	case "insert_batch":
		conn, err := pgx.Connect(ctx, rawURL)
		if err != nil {
			return err
		}
		defer conn.Close(ctx)
		if err := pgReset(ctx, conn, 0, false); err != nil {
			return err
		}
		texts, blobs := makeData()
		t0 := time.Now()
		tx, err := conn.Begin(ctx)
		if err != nil {
			return err
		}
		fullSQL := multiInsertSQL(insertBatchChunkPGMySQL, "postgres")
		if _, err := tx.Prepare(ctx, "ins_batch_full", fullSQL); err != nil {
			return err
		}
		for start := uint64(1); start <= n; {
			take := int(n - start + 1)
			if take > insertBatchChunkPGMySQL {
				take = insertBatchChunkPGMySQL
			}
			args := make([]any, 0, take*5)
			for off := 0; off < take; off++ {
				k := start + uint64(off)
				m := k % 16
				args = append(args, int64(k), int64(k*7), texts[m], float64(k)*0.5, blobs[m])
			}
			if take == insertBatchChunkPGMySQL {
				if _, err := tx.Exec(ctx, "ins_batch_full", args...); err != nil {
					return err
				}
			} else {
				if _, err := tx.Exec(ctx, multiInsertSQL(take, "postgres"), args...); err != nil {
					return err
				}
			}
			start += uint64(take)
		}
		if err := tx.Commit(ctx); err != nil {
			return err
		}
		ns := time.Since(t0).Nanoseconds()
		c, err := pgCount(ctx, conn)
		if err != nil {
			return err
		}
		report("insert_batch", n, ns, c)
		return nil

	case "bulk":
		conn, err := pgx.Connect(ctx, rawURL)
		if err != nil {
			return err
		}
		defer conn.Close(ctx)
		if err := pgReset(ctx, conn, 0, false); err != nil {
			return err
		}
		texts, blobs := makeData()
		recs := make([]rec, n)
		for k := uint64(1); k <= n; k++ {
			m := k % 16
			recs[k-1] = rec{id: int64(k), i: int64(k * 7), s: texts[m], r: float64(k) * 0.5, b: blobs[m]}
		}
		t0 := time.Now()
		tx, err := conn.Begin(ctx)
		if err != nil {
			return err
		}
		if _, err := tx.CopyFrom(ctx, pgx.Identifier{"crux_remote_bench"},
			[]string{"id", "i", "s", "r", "b"},
			pgx.CopyFromSlice(len(recs), func(i int) ([]any, error) {
				r := &recs[i]
				return []any{r.id, r.i, r.s, r.r, r.b}, nil
			}),
		); err != nil {
			return err
		}
		if err := tx.Commit(ctx); err != nil {
			return err
		}
		ns := time.Since(t0).Nanoseconds()
		c, err := pgCount(ctx, conn)
		if err != nil {
			return err
		}
		report("bulk", n, ns, c)
		return nil

	case "batch":
		conn, err := pgx.Connect(ctx, rawURL)
		if err != nil {
			return err
		}
		defer conn.Close(ctx)
		if err := pgReset(ctx, conn, 0, false); err != nil {
			return err
		}
		texts, blobs := makeData()
		totalPairs := n / 2
		var check uint64
		t0 := time.Now()
		for done := uint64(0); done < totalPairs; {
			chunk := totalPairs - done
			if chunk > batchPairs {
				chunk = batchPairs
			}
			b := &pgx.Batch{}
			for k := uint64(0); k < chunk; k++ {
				id := int64(done + k + 1)
				m := (done + k + 1) % 16
				b.Queue("INSERT INTO crux_remote_bench (id, i, s, r, b) VALUES ($1, $2, $3, $4, $5)",
					id, id*7, texts[m], float64(id)*0.5, blobs[m])
			}
			for k := uint64(0); k < chunk; k++ {
				id := int64(done + k + 1)
				b.Queue("SELECT i, s, r, b FROM crux_remote_bench WHERE id = $1", id)
			}
			br := conn.SendBatch(ctx, b)
			for k := uint64(0); k < chunk; k++ {
				if _, err := br.Exec(); err != nil {
					br.Close()
					return err
				}
			}
			for k := uint64(0); k < chunk; k++ {
				var i int64
				var s string
				var r float64
				var bl []byte
				if err := br.QueryRow().Scan(&i, &s, &r, &bl); err != nil {
					br.Close()
					return err
				}
				check += uint64(i) + uint64(len(s)) + uint64(r) + uint64(len(bl))
			}
			if err := br.Close(); err != nil {
				return err
			}
			done += chunk
		}
		report("batch", totalPairs*2, time.Since(t0).Nanoseconds(), check)
		return nil

	case "select_pk":
		conn, err := pgx.Connect(ctx, rawURL)
		if err != nil {
			return err
		}
		defer conn.Close(ctx)
		if err := pgReset(ctx, conn, rows, false); err != nil {
			return err
		}
		var check uint64
		t0 := time.Now()
		for op := uint64(0); op < n; op++ {
			var i int64
			var s string
			var r float64
			var b []byte
			if err := conn.QueryRow(ctx, "SELECT i, s, r, b FROM crux_remote_bench WHERE id = $1", pkOf(op, rows)).Scan(&i, &s, &r, &b); err != nil {
				return err
			}
			check += uint64(i) + uint64(len(s)) + uint64(r) + uint64(len(b))
		}
		report("select_pk", n, time.Since(t0).Nanoseconds(), check)
		return nil

	case "scan":
		conn, err := pgx.Connect(ctx, rawURL)
		if err != nil {
			return err
		}
		defer conn.Close(ctx)
		if err := pgReset(ctx, conn, rows, false); err != nil {
			return err
		}
		out := make([]rec, 0, rows)
		t0 := time.Now()
		q, err := conn.Query(ctx, "SELECT id, i, s, r, b FROM crux_remote_bench")
		if err != nil {
			return err
		}
		for q.Next() {
			var x rec
			if err := q.Scan(&x.id, &x.i, &x.s, &x.r, &x.b); err != nil {
				return err
			}
			out = append(out, x)
		}
		if err := q.Err(); err != nil {
			return err
		}
		q.Close()
		ns := time.Since(t0).Nanoseconds()
		var check uint64
		for idx := range out {
			check += recCheck(&out[idx])
		}
		report("scan", uint64(len(out)), ns, check)
		return nil

	case "scan_rich":
		conn, err := pgx.Connect(ctx, rawURL)
		if err != nil {
			return err
		}
		defer conn.Close(ctx)
		if err := pgReset(ctx, conn, rows, true); err != nil {
			return err
		}
		out := make([]richRec, 0, rows)
		t0 := time.Now()
		q, err := conn.Query(ctx, "SELECT id, b_flag, i32_val, i64_val, f64_val, dec_val, d_val, ts_val, u_val, bin_val FROM crux_remote_rich")
		if err != nil {
			return err
		}
		for q.Next() {
			var x richRec
			var dec pgtype.Numeric
			var d pgtype.Date
			var ts pgtype.Timestamp
			var u pgtype.UUID
			if err := q.Scan(&x.id, &x.bFlag, &x.i32Val, &x.i64Val, &x.f64Val, &dec, &d, &ts, &u, &x.binVal); err != nil {
				return err
			}
			if dec.Valid {
				s := decimal.NewFromBigInt(dec.Int, dec.Exp).String()
				x.decStr = &s
			}
			if d.Valid {
				t := d.Time
				x.dVal = &t
			}
			if ts.Valid {
				t := ts.Time
				x.tsVal = &t
			}
			if u.Valid {
				ub := u.Bytes
				x.uBytes = &ub
			}
			out = append(out, x)
		}
		if err := q.Err(); err != nil {
			return err
		}
		q.Close()
		ns := time.Since(t0).Nanoseconds()
		var check uint64
		for idx := range out {
			check += richCheck(&out[idx])
		}
		report("scan_rich", uint64(len(out)), ns, check)
		return nil

	case "pool_read", "concurrent":
		if threads == 0 {
			os.Exit(2)
		}
		if workload == "concurrent" {
			runtime.GOMAXPROCS(1)
		}
		poolSize := int32(threads)
		if workload == "concurrent" && poolSize > poolConnsConcurrent {
			poolSize = poolConnsConcurrent
		}
		cfg, err := pgxpool.ParseConfig(rawURL)
		if err != nil {
			return err
		}
		cfg.MaxConns = poolSize
		cfg.MinConns = poolSize
		pool, err := pgxpool.NewWithConfig(ctx, cfg)
		if err != nil {
			return err
		}
		defer pool.Close()
		c0, err := pool.Acquire(ctx)
		if err != nil {
			return err
		}
		if err := pgReset(ctx, c0.Conn(), rows, false); err != nil {
			c0.Release()
			return err
		}
		c0.Release()

		held := make([]*pgxpool.Conn, 0, int(poolSize))
		for t := int32(0); t < poolSize; t++ {
			hc, err := pool.Acquire(ctx)
			if err != nil {
				for _, x := range held {
					x.Release()
				}
				return err
			}
			held = append(held, hc)
		}
		for _, hc := range held {
			hc.Release()
		}

		per := n / threads
		if per == 0 {
			per = 1
		}
		sums := make([]uint64, threads)
		errs := make([]error, threads)
		var wg sync.WaitGroup
		t0 := time.Now()
		for t := uint64(0); t < threads; t++ {
			wg.Add(1)
			go func(tid uint64) {
				defer wg.Done()
				var check uint64
				for op := uint64(0); op < per; op++ {
					var i int64
					var s string
					var r float64
					var b []byte
					if err := pool.QueryRow(ctx, "SELECT i, s, r, b FROM crux_remote_bench WHERE id = $1",
						pkOf(op*31+tid*1000003, rows)).Scan(&i, &s, &r, &b); err != nil {
						errs[tid] = err
						return
					}
					check += uint64(i) + uint64(len(s)) + uint64(r) + uint64(len(b))
				}
				sums[tid] = check
			}(t)
		}
		wg.Wait()
		ns := time.Since(t0).Nanoseconds()
		var check uint64
		for t := uint64(0); t < threads; t++ {
			if errs[t] != nil {
				return errs[t]
			}
			check += sums[t]
		}
		report(workload, per*threads, ns, check)
		return nil

	default:
		os.Exit(3)
	}
	return nil
}

// -----------------------------------------------------------------------------
// MySQL & SQL Server (database/sql)
// -----------------------------------------------------------------------------

func mysqlDSNFromURL(rawURL string) (string, error) {
	u, err := url.Parse(rawURL)
	if err != nil {
		return "", err
	}
	pw, _ := u.User.Password()
	dbName := strings.TrimPrefix(u.Path, "/")
	return fmt.Sprintf("%s:%s@tcp(%s)/%s?parseTime=true&tls=false", u.User.Username(), pw, u.Host, dbName), nil
}

func sqlReset(db *sql.DB, dialect string, rows uint64, rich bool) error {
	d := mssqlDDL
	if dialect == "mysql" {
		d = mysqlDDL
	}
	if rich {
		if _, err := db.Exec(d.richDrop); err != nil {
			return err
		}
		if _, err := db.Exec(d.richCreate); err != nil {
			return err
		}
		if rows > 0 {
			if d.pre != "" {
				if _, err := db.Exec(d.pre); err != nil {
					return err
				}
			}
			if _, err := db.Exec(d.richHead + strconv.FormatUint(rows, 10) + d.richTail); err != nil {
				return err
			}
		}
		return nil
	}
	if _, err := db.Exec(d.drop); err != nil {
		return err
	}
	if _, err := db.Exec(d.create); err != nil {
		return err
	}
	if rows > 0 {
		if d.pre != "" {
			if _, err := db.Exec(d.pre); err != nil {
				return err
			}
		}
		if _, err := db.Exec(d.head + strconv.FormatUint(rows, 10) + d.tail); err != nil {
			return err
		}
	}
	return nil
}

func mssqlDSNFromURL(rawURL string) (string, error) {
	u, err := url.Parse(rawURL)
	if err != nil {
		return rawURL, err
	}
	q := u.Query()
	if dbName := strings.TrimPrefix(u.Path, "/"); dbName != "" {
		if q.Get("database") == "" {
			q.Set("database", dbName)
		}
		u.Path = ""
	}
	if ca := q.Get("ssl-ca"); ca != "" {
		q.Del("ssl-ca")
		q.Set("certificate", ca)
	}
	if strings.EqualFold(q.Get("encrypt"), "mandatory") {
		q.Set("encrypt", "true")
	}
	u.RawQuery = q.Encode()
	return u.String(), nil
}

func sqlCount(db *sql.DB, dialect string) (uint64, error) {
	var c int64
	q := "SELECT COUNT(*) FROM crux_remote_bench"
	if dialect == "mssql" {
		q = "SELECT CAST(COUNT(*) AS BIGINT) FROM crux_remote_bench"
	}
	err := db.QueryRow(q).Scan(&c)
	return uint64(c), err
}

func runDatabaseSQL(dialect, rawURL, workload string, n, rows, threads uint64) error {
	driver := "sqlserver"
	dsn, err := mssqlDSNFromURL(rawURL)
	if err != nil {
		return err
	}
	if dialect == "mysql" {
		driver = "mysql"
		dsn, err = mysqlDSNFromURL(rawURL)
		if err != nil {
			return err
		}
	}
	db, err := sql.Open(driver, dsn)
	if err != nil {
		return err
	}
	defer db.Close()

	insSQL := "INSERT INTO crux_remote_bench (id, i, s, r, b) VALUES (@p1, @p2, @p3, @p4, @p5)"
	selSQL := "SELECT i, s, r, b FROM crux_remote_bench WHERE id = @p1"
	if dialect == "mysql" {
		insSQL = "INSERT INTO crux_remote_bench (id, i, s, r, b) VALUES (?, ?, ?, ?, ?)"
		selSQL = "SELECT i, s, r, b FROM crux_remote_bench WHERE id = ?"
	}

	switch workload {
	case "insert_bulk":
		if err := sqlReset(db, dialect, 0, false); err != nil {
			return err
		}
		texts, blobs := makeData()
		t0 := time.Now()
		tx, err := db.Begin()
		if err != nil {
			return err
		}
		st, err := tx.Prepare(insSQL)
		if err != nil {
			return err
		}
		for k := uint64(1); k <= n; k++ {
			m := k % 16
			if _, err := st.Exec(int64(k), int64(k*7), texts[m], float64(k)*0.5, blobs[m]); err != nil {
				return err
			}
		}
		st.Close()
		if err := tx.Commit(); err != nil {
			return err
		}
		ns := time.Since(t0).Nanoseconds()
		c, err := sqlCount(db, dialect)
		if err != nil {
			return err
		}
		report("insert_bulk", n, ns, c)
		return nil

	case "insert_batch", "bulk":
		if workload == "bulk" && dialect == "mssql" {
			if err := sqlReset(db, dialect, 0, false); err != nil {
				return err
			}
			texts, blobs := makeData()
			t0 := time.Now()
			tx, err := db.Begin()
			if err != nil {
				return err
			}
			st, err := tx.Prepare(mssql.CopyIn("crux_remote_bench", mssql.BulkOptions{}, "id", "i", "s", "r", "b"))
			if err != nil {
				return err
			}
			for k := uint64(1); k <= n; k++ {
				m := k % 16
				if _, err := st.Exec(int64(k), int64(k*7), texts[m], float64(k)*0.5, blobs[m]); err != nil {
					st.Close()
					return err
				}
			}
			if _, err := st.Exec(); err != nil {
				st.Close()
				return err
			}
			if err := st.Close(); err != nil {
				return err
			}
			if err := tx.Commit(); err != nil {
				return err
			}
			ns := time.Since(t0).Nanoseconds()
			c, err := sqlCount(db, dialect)
			if err != nil {
				return err
			}
			report("bulk", n, ns, c)
			return nil
		}
		chunkSize := insertBatchChunkPGMySQL
		if dialect == "mssql" {
			chunkSize = insertBatchChunkMSSQL
		}
		if workload == "bulk" {
			chunkSize = bulkMySQLChunk
		}
		if err := sqlReset(db, dialect, 0, false); err != nil {
			return err
		}
		texts, blobs := makeData()
		t0 := time.Now()
		tx, err := db.Begin()
		if err != nil {
			return err
		}
		fullSQL := multiInsertSQL(chunkSize, dialect)
		fullSt, err := tx.Prepare(fullSQL)
		if err != nil {
			return err
		}
		for start := uint64(1); start <= n; {
			take := int(n - start + 1)
			if take > chunkSize {
				take = chunkSize
			}
			args := make([]any, 0, take*5)
			for off := 0; off < take; off++ {
				k := start + uint64(off)
				m := k % 16
				args = append(args, int64(k), int64(k*7), texts[m], float64(k)*0.5, blobs[m])
			}
			if take == chunkSize {
				if _, err := fullSt.Exec(args...); err != nil {
					fullSt.Close()
					return err
				}
			} else {
				if _, err := tx.Exec(multiInsertSQL(take, dialect), args...); err != nil {
					fullSt.Close()
					return err
				}
			}
			start += uint64(take)
		}
		fullSt.Close()
		if err := tx.Commit(); err != nil {
			return err
		}
		ns := time.Since(t0).Nanoseconds()
		c, err := sqlCount(db, dialect)
		if err != nil {
			return err
		}
		report(workload, n, ns, c)
		return nil

	case "batch":
		if err := sqlReset(db, dialect, 0, false); err != nil {
			return err
		}
		texts, blobs := makeData()
		totalPairs := n / 2
		insSt, err := db.Prepare(insSQL)
		if err != nil {
			return err
		}
		defer insSt.Close()
		selSt, err := db.Prepare(selSQL)
		if err != nil {
			return err
		}
		defer selSt.Close()
		var check uint64
		t0 := time.Now()
		for done := uint64(0); done < totalPairs; {
			chunk := totalPairs - done
			if chunk > batchPairs {
				chunk = batchPairs
			}
			tx, err := db.Begin()
			if err != nil {
				return err
			}
			txIns := tx.Stmt(insSt)
			txSel := tx.Stmt(selSt)
			for k := uint64(0); k < chunk; k++ {
				id := int64(done + k + 1)
				m := (done + k + 1) % 16
				if _, err := txIns.Exec(id, id*7, texts[m], float64(id)*0.5, blobs[m]); err != nil {
					return err
				}
			}
			for k := uint64(0); k < chunk; k++ {
				id := int64(done + k + 1)
				var i int64
				var s string
				var r float64
				var b []byte
				if err := txSel.QueryRow(id).Scan(&i, &s, &r, &b); err != nil {
					return err
				}
				check += uint64(i) + uint64(len(s)) + uint64(r) + uint64(len(b))
			}
			if err := tx.Commit(); err != nil {
				return err
			}
			done += chunk
		}
		report("batch", totalPairs*2, time.Since(t0).Nanoseconds(), check)
		return nil

	case "select_pk":
		if err := sqlReset(db, dialect, rows, false); err != nil {
			return err
		}
		db.SetMaxOpenConns(1)
		var check uint64
		t0 := time.Now()
		st, err := db.Prepare(selSQL)
		if err != nil {
			return err
		}
		for op := uint64(0); op < n; op++ {
			var i int64
			var s string
			var r float64
			var b []byte
			if err := st.QueryRow(pkOf(op, rows)).Scan(&i, &s, &r, &b); err != nil {
				return err
			}
			check += uint64(i) + uint64(len(s)) + uint64(r) + uint64(len(b))
		}
		st.Close()
		report("select_pk", n, time.Since(t0).Nanoseconds(), check)
		return nil

	case "scan":
		if err := sqlReset(db, dialect, rows, false); err != nil {
			return err
		}
		out := make([]rec, 0, rows)
		t0 := time.Now()
		st, err := db.Prepare("SELECT id, i, s, r, b FROM crux_remote_bench")
		if err != nil {
			return err
		}
		q, err := st.Query()
		if err != nil {
			st.Close()
			return err
		}
		for q.Next() {
			var x rec
			if err := q.Scan(&x.id, &x.i, &x.s, &x.r, &x.b); err != nil {
				q.Close()
				st.Close()
				return err
			}
			out = append(out, x)
		}
		if err := q.Err(); err != nil {
			q.Close()
			st.Close()
			return err
		}
		q.Close()
		st.Close()
		ns := time.Since(t0).Nanoseconds()
		var check uint64
		for idx := range out {
			check += recCheck(&out[idx])
		}
		report("scan", uint64(len(out)), ns, check)
		return nil

	case "scan_rich":
		if err := sqlReset(db, dialect, rows, true); err != nil {
			return err
		}
		out := make([]richRec, 0, rows)
		t0 := time.Now()
		st, err := db.Prepare("SELECT id, b_flag, i32_val, i64_val, f64_val, dec_val, d_val, ts_val, u_val, bin_val FROM crux_remote_rich")
		if err != nil {
			return err
		}
		q, err := st.Query()
		if err != nil {
			st.Close()
			return err
		}
		for q.Next() {
			var x richRec
			var dec sql.NullString
			var d, ts sql.NullTime
			if dialect == "mssql" {
				var u mssql.NullUniqueIdentifier
				if err := q.Scan(&x.id, &x.bFlag, &x.i32Val, &x.i64Val, &x.f64Val, &dec, &d, &ts, &u, &x.binVal); err != nil {
					q.Close()
					st.Close()
					return err
				}
				if u.Valid {
					parsed, err := uuid.Parse(u.UUID.String())
					if err != nil {
						q.Close()
						st.Close()
						return err
					}
					ub := [16]byte(parsed)
					x.uBytes = &ub
				}
			} else {
				var u sql.NullString
				if err := q.Scan(&x.id, &x.bFlag, &x.i32Val, &x.i64Val, &x.f64Val, &dec, &d, &ts, &u, &x.binVal); err != nil {
					q.Close()
					st.Close()
					return err
				}
				if u.Valid {
					parsed, err := uuid.Parse(strings.TrimSpace(u.String))
					if err != nil {
						q.Close()
						st.Close()
						return err
					}
					ub := [16]byte(parsed)
					x.uBytes = &ub
				}
			}
			if dec.Valid {
				parsedDec, err := decimal.NewFromString(dec.String)
				if err != nil {
					q.Close()
					st.Close()
					return err
				}
				s := parsedDec.String()
				x.decStr = &s
			}
			if d.Valid {
				t := d.Time
				x.dVal = &t
			}
			if ts.Valid {
				t := ts.Time
				x.tsVal = &t
			}
			out = append(out, x)
		}
		if err := q.Err(); err != nil {
			q.Close()
			st.Close()
			return err
		}
		q.Close()
		st.Close()
		ns := time.Since(t0).Nanoseconds()
		var check uint64
		for idx := range out {
			check += richCheck(&out[idx])
		}
		report("scan_rich", uint64(len(out)), ns, check)
		return nil

	case "pool_read", "concurrent":
		if threads == 0 {
			os.Exit(2)
		}
		if workload == "concurrent" {
			runtime.GOMAXPROCS(1)
		}
		if err := sqlReset(db, dialect, rows, false); err != nil {
			return err
		}
		poolSize := int(threads)
		if workload == "concurrent" && poolSize > poolConnsConcurrent {
			poolSize = poolConnsConcurrent
		}
		db.SetMaxOpenConns(poolSize)
		db.SetMaxIdleConns(poolSize)
		st, err := db.Prepare(selSQL)
		if err != nil {
			return err
		}
		var warm sync.WaitGroup
		for t := 0; t < poolSize; t++ {
			warm.Add(1)
			go func() {
				defer warm.Done()
				c, err := db.Conn(context.Background())
				if err == nil {
					time.Sleep(50 * time.Millisecond)
					c.Close()
				}
			}()
		}
		warm.Wait()
		per := n / threads
		if per == 0 {
			per = 1
		}
		sums := make([]uint64, threads)
		errs := make([]error, threads)
		var wg sync.WaitGroup
		t0 := time.Now()
		for t := uint64(0); t < threads; t++ {
			wg.Add(1)
			go func(tid uint64) {
				defer wg.Done()
				var check uint64
				for op := uint64(0); op < per; op++ {
					var i int64
					var s string
					var r float64
					var b []byte
					if err := st.QueryRow(pkOf(op*31+tid*1000003, rows)).Scan(&i, &s, &r, &b); err != nil {
						errs[tid] = err
						return
					}
					check += uint64(i) + uint64(len(s)) + uint64(r) + uint64(len(b))
				}
				sums[tid] = check
			}(t)
		}
		wg.Wait()
		ns := time.Since(t0).Nanoseconds()
		var check uint64
		for t := uint64(0); t < threads; t++ {
			if errs[t] != nil {
				return errs[t]
			}
			check += sums[t]
		}
		report(workload, per*threads, ns, check)
		return nil

	default:
		os.Exit(3)
	}
	return nil
}

func main() {
	rawURL := os.Getenv("SQL_BENCH_URL")
	dialect := os.Getenv("SQL_BENCH_DIALECT")
	if dialect == "" {
		dialect = "mssql"
	}
	if len(os.Args) < 5 || rawURL == "" {
		os.Exit(2)
	}
	n, _ := strconv.ParseUint(os.Args[2], 10, 64)
	rows, _ := strconv.ParseUint(os.Args[3], 10, 64)
	threads, _ := strconv.ParseUint(os.Args[4], 10, 64)
	var err error
	if dialect == "postgres" {
		err = runPostgres(rawURL, os.Args[1], n, rows, threads)
	} else {
		err = runDatabaseSQL(dialect, rawURL, os.Args[1], n, rows, threads)
	}
	if err != nil {
		fmt.Fprintln(os.Stderr, "sql error:", err)
		os.Exit(1)
	}
}
