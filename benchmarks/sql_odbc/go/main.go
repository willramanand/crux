// std::sql ODBC bench twin: database/sql + go-mssqldb (native TDS, no ODBC) against the same
// SQL Server as ../crux/main.cx. Same arguments, SQL, data and output line; see ../README.md.
//
// Usage: go_sql_odbc <workload> <n> <setup_rows> <threads>  ($SQL_BENCH_URL = sqlserver:// URL)
package main

import (
	"context"
	"database/sql"
	"fmt"
	"os"
	"strconv"
	"sync"
	"time"

	_ "github.com/microsoft/go-mssqldb"
)

const setupHead = "INSERT INTO crux_odbc_bench (id, i, s, r, b) SELECT n, n * 7, CONCAT(N'sqlbench-text-payload-', RIGHT(CONCAT('0', n % 16), 2)), n * 0.5, CAST(REPLICATE(CHAR(65 + n % 16), 32) AS VARBINARY(32)) FROM (SELECT TOP ("
const setupTail = ") ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS n FROM sys.all_objects a CROSS JOIN sys.all_objects b) x"

type rec struct {
	id, i int64
	s     string
	r     float64
	b     []byte
}

func pkOf(op, rows uint64) int64 { return int64(op*2654435761%rows + 1) }

func report(w string, ops uint64, ns int64, check uint64) {
	fmt.Printf("ok workload=%s ops=%d ns=%d check=%d\n", w, ops, ns, check)
}

func resetTable(db *sql.DB, rows uint64) error {
	if _, err := db.Exec("IF OBJECT_ID(N'crux_odbc_bench', N'U') IS NOT NULL DROP TABLE crux_odbc_bench"); err != nil {
		return err
	}
	if _, err := db.Exec("CREATE TABLE crux_odbc_bench (id BIGINT NOT NULL PRIMARY KEY, i BIGINT NOT NULL, s NVARCHAR(64) NOT NULL, r FLOAT NOT NULL, b VARBINARY(32) NOT NULL)"); err != nil {
		return err
	}
	if rows > 0 {
		if _, err := db.Exec(setupHead + strconv.FormatUint(rows, 10) + setupTail); err != nil {
			return err
		}
	}
	return nil
}

func count(db *sql.DB) (uint64, error) {
	var c int64
	err := db.QueryRow("SELECT CAST(COUNT(*) AS BIGINT) FROM crux_odbc_bench").Scan(&c)
	return uint64(c), err
}

func data() ([]string, [][]byte) {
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

func insertBulk(db *sql.DB, n uint64) error {
	if err := resetTable(db, 0); err != nil {
		return err
	}
	texts, blobs := data()
	t0 := time.Now()
	tx, err := db.Begin()
	if err != nil {
		return err
	}
	st, err := tx.Prepare("INSERT INTO crux_odbc_bench (id, i, s, r, b) VALUES (@p1, @p2, @p3, @p4, @p5)")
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
	c, err := count(db)
	if err != nil {
		return err
	}
	report("insert_bulk", n, ns, c)
	return nil
}

func readPoint(st *sql.Stmt, id int64) (uint64, error) {
	var i int64
	var s string
	var r float64
	var b []byte
	if err := st.QueryRow(id).Scan(&i, &s, &r, &b); err != nil {
		return 0, err
	}
	return uint64(i) + uint64(len(s)) + uint64(r) + uint64(len(b)), nil
}

func selectPk(db *sql.DB, n, rows uint64) error {
	if err := resetTable(db, rows); err != nil {
		return err
	}
	db.SetMaxOpenConns(1)
	var check uint64
	t0 := time.Now()
	st, err := db.Prepare("SELECT i, s, r, b FROM crux_odbc_bench WHERE id = @p1")
	if err != nil {
		return err
	}
	for op := uint64(0); op < n; op++ {
		c, err := readPoint(st, pkOf(op, rows))
		if err != nil {
			return err
		}
		check += c
	}
	st.Close()
	report("select_pk", n, time.Since(t0).Nanoseconds(), check)
	return nil
}

func scan(db *sql.DB, rows uint64) error {
	if err := resetTable(db, rows); err != nil {
		return err
	}
	var out []rec
	t0 := time.Now()
	q, err := db.Query("SELECT id, i, s, r, b FROM crux_odbc_bench")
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
	for _, x := range out {
		check += uint64(x.id) + uint64(x.i) + uint64(len(x.s)) + uint64(x.r) + uint64(len(x.b))
	}
	report("scan", uint64(len(out)), ns, check)
	return nil
}

// Shared sql.DB pool capped at `threads` connections (opened before the clock starts) and a
// pool-aware prepared Stmt, one QueryRow per lookup.
func poolRead(db *sql.DB, n, rows, threads uint64) error {
	if err := resetTable(db, rows); err != nil {
		return err
	}
	db.SetMaxOpenConns(int(threads))
	db.SetMaxIdleConns(int(threads))
	st, err := db.Prepare("SELECT i, s, r, b FROM crux_odbc_bench WHERE id = @p1")
	if err != nil {
		return err
	}
	// Warm every pooled connection (and the statement on it).
	var warm sync.WaitGroup
	for t := uint64(0); t < threads; t++ {
		warm.Add(1)
		go func() {
			defer warm.Done()
			conn, err := db.Conn(context.Background())
			if err == nil {
				time.Sleep(50 * time.Millisecond)
				conn.Close()
			}
		}()
	}
	warm.Wait()
	per := n / threads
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
				c, err := readPoint(st, pkOf(op*31+tid*1000003, rows))
				if err != nil {
					errs[tid] = err
					return
				}
				check += c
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
	report("pool_read", per*threads, ns, check)
	return nil
}

func main() {
	url := os.Getenv("SQL_BENCH_URL")
	if len(os.Args) < 5 || url == "" {
		os.Exit(2)
	}
	n, _ := strconv.ParseUint(os.Args[2], 10, 64)
	rows, _ := strconv.ParseUint(os.Args[3], 10, 64)
	threads, _ := strconv.ParseUint(os.Args[4], 10, 64)
	db, err := sql.Open("sqlserver", url)
	if err != nil {
		fmt.Fprintln(os.Stderr, "sql error:", err)
		os.Exit(1)
	}
	defer db.Close()
	switch os.Args[1] {
	case "insert_bulk":
		err = insertBulk(db, n)
	case "select_pk":
		err = selectPk(db, n, rows)
	case "scan":
		err = scan(db, rows)
	case "pool_read":
		if threads == 0 {
			os.Exit(2)
		}
		err = poolRead(db, n, rows, threads)
	default:
		os.Exit(3)
	}
	if err != nil {
		fmt.Fprintln(os.Stderr, "sql error:", err)
		os.Exit(1)
	}
}
