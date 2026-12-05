// database/sql + modernc.org/sqlite (pure-Go SQLite, no cgo) twin of ../crux/main.cx: same CLI,
// SQL, PRAGMAs, data and `ok workload=.. ops=.. ns=.. check=..` output line (see that file's
// header). mattn/go-sqlite3 needs cgo + gcc; the bench host has no gcc, so the pure-Go driver
// is used and labelled as such by ../run.py.
package main

import (
	"database/sql"
	"fmt"
	"os"
	"strconv"
	"strings"
	"sync"
	"time"

	_ "modernc.org/sqlite"
)

type rec struct {
	id int64
	i  int64
	s  string
	r  float64
	b  []byte
}

type data struct {
	texts []string
	blobs [][]byte
}

func makeData() data {
	d := data{}
	for k := 0; k < 16; k++ {
		d.texts = append(d.texts, fmt.Sprintf("sqlbench-text-payload-%02d", k))
		b := make([]byte, 32)
		for j := 0; j < 32; j++ {
			b[j] = byte((k*16 + j) & 255)
		}
		d.blobs = append(d.blobs, b)
	}
	return d
}

func report(w string, ops uint64, ns int64, check uint64) {
	fmt.Printf("ok workload=%s ops=%d ns=%d check=%d\n", w, ops, ns, check)
}

// openDB returns a sql.DB whose every pooled connection gets the same PRAGMAs (DSN _pragma).
// maxConns 1 = single-connection workloads (also required for one shared :memory: database).
func openDB(path string, maxConns int) (*sql.DB, error) {
	dsn := "file:" + path + "?_pragma=journal_mode(WAL)&_pragma=synchronous(NORMAL)"
	if path == ":memory:" {
		dsn = ":memory:?_pragma=journal_mode(WAL)&_pragma=synchronous(NORMAL)"
	}
	db, err := sql.Open("sqlite", dsn)
	if err != nil {
		return nil, err
	}
	db.SetMaxOpenConns(maxConns)
	db.SetMaxIdleConns(maxConns)
	db.SetConnMaxLifetime(0)
	_, err = db.Exec("CREATE TABLE IF NOT EXISTS t (id INTEGER PRIMARY KEY, i INTEGER NOT NULL, s TEXT NOT NULL, r REAL NOT NULL, b BLOB NOT NULL)")
	if err != nil {
		return nil, err
	}
	return db, nil
}

const insertSQL = "INSERT INTO t (id, i, s, r, b) VALUES (?, ?, ?, ?, ?)"

func insertRows(db *sql.DB, d *data, n uint64) error {
	tx, err := db.Begin()
	if err != nil {
		return err
	}
	st, err := tx.Prepare(insertSQL)
	if err != nil {
		return err
	}
	for k := uint64(1); k <= n; k++ {
		m := k % 16
		if _, err := st.Exec(int64(k), int64(k*7), d.texts[m], float64(k)*0.5, d.blobs[m]); err != nil {
			return err
		}
	}
	st.Close()
	return tx.Commit()
}

func count(db *sql.DB) (uint64, error) {
	var c int64
	err := db.QueryRow("SELECT COUNT(*) FROM t").Scan(&c)
	return uint64(c), err
}

func wInsertBulk(name, path string, n uint64) error {
	d := makeData()
	db, err := openDB(path, 1)
	if err != nil {
		return err
	}
	defer db.Close()
	t0 := time.Now()
	if err := insertRows(db, &d, n); err != nil {
		return err
	}
	ns := time.Since(t0).Nanoseconds()
	c, err := count(db)
	if err != nil {
		return err
	}
	report(name, n, ns, c)
	return nil
}

func wInsertAutocommit(path string, n uint64) error {
	d := makeData()
	db, err := openDB(path, 1)
	if err != nil {
		return err
	}
	defer db.Close()
	t0 := time.Now()
	st, err := db.Prepare(insertSQL)
	if err != nil {
		return err
	}
	for k := uint64(1); k <= n; k++ {
		m := k % 16
		if _, err := st.Exec(int64(k), int64(k*7), d.texts[m], float64(k)*0.5, d.blobs[m]); err != nil {
			return err
		}
	}
	st.Close()
	ns := time.Since(t0).Nanoseconds()
	c, err := count(db)
	if err != nil {
		return err
	}
	report("insert_autocommit", n, ns, c)
	return nil
}

func pkOf(op, rows uint64) int64 {
	return int64(op*2654435761%rows + 1)
}

func wSelectPK(name, path string, n, rows uint64) error {
	d := makeData()
	db, err := openDB(path, 1)
	if err != nil {
		return err
	}
	defer db.Close()
	if err := insertRows(db, &d, rows); err != nil {
		return err
	}
	var check uint64
	t0 := time.Now()
	st, err := db.Prepare("SELECT i, s, r, b FROM t WHERE id = ?")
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
	ns := time.Since(t0).Nanoseconds()
	report(name, n, ns, check)
	return nil
}

func wScan(path string, rows uint64) error {
	d := makeData()
	db, err := openDB(path, 1)
	if err != nil {
		return err
	}
	defer db.Close()
	if err := insertRows(db, &d, rows); err != nil {
		return err
	}
	t0 := time.Now()
	q, err := db.Query("SELECT id, i, s, r, b FROM t")
	if err != nil {
		return err
	}
	var out []rec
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
	report("scan_raw", uint64(len(out)), ns, check)
	return nil
}

// wScanRef scans through sql.RawBytes (driver memory, valid until the next Next): no per-row
// string / []byte allocation for the TEXT and BLOB columns.
func wScanRef(path string, rows uint64) error {
	d := makeData()
	db, err := openDB(path, 1)
	if err != nil {
		return err
	}
	defer db.Close()
	if err := insertRows(db, &d, rows); err != nil {
		return err
	}
	t0 := time.Now()
	q, err := db.Query("SELECT id, i, s, r, b FROM t")
	if err != nil {
		return err
	}
	var check, n uint64
	var id, i int64
	var r float64
	var s, b sql.RawBytes
	for q.Next() {
		if err := q.Scan(&id, &i, &s, &r, &b); err != nil {
			return err
		}
		check += uint64(id) + uint64(i) + uint64(len(s)) + uint64(r) + uint64(len(b))
		n++
	}
	if err := q.Err(); err != nil {
		return err
	}
	q.Close()
	ns := time.Since(t0).Nanoseconds()
	report("scan_ref", n, ns, check)
	return nil
}

func wAggregate(path string, n, rows uint64) error {
	d := makeData()
	db, err := openDB(path, 1)
	if err != nil {
		return err
	}
	defer db.Close()
	if err := insertRows(db, &d, rows); err != nil {
		return err
	}
	var check uint64
	t0 := time.Now()
	st, err := db.Prepare("SELECT i % 100 AS g, COUNT(*) AS c, SUM(i) AS si, AVG(r) AS ar, MAX(length(s)) AS ml FROM t GROUP BY g ORDER BY g")
	if err != nil {
		return err
	}
	for k := uint64(0); k < n; k++ {
		q, err := st.Query()
		if err != nil {
			return err
		}
		for q.Next() {
			var g, c, si, ml int64
			var ar float64
			if err := q.Scan(&g, &c, &si, &ar, &ml); err != nil {
				return err
			}
			check += uint64(g) + uint64(c) + uint64(si) + uint64(ar) + uint64(ml)
		}
		if err := q.Err(); err != nil {
			return err
		}
		q.Close()
	}
	st.Close()
	ns := time.Since(t0).Nanoseconds()
	report("aggregate", n, ns, check)
	return nil
}

// wPoolRead: N goroutines share one sql.DB (its built-in pool, max N conns) and one pool-aware
// prepared statement; every lookup checks a connection out and back in.
func wPoolRead(path string, n, rows, threads uint64) error {
	d := makeData()
	{
		db, err := openDB(path, 1)
		if err != nil {
			return err
		}
		if err := insertRows(db, &d, rows); err != nil {
			return err
		}
		db.Close()
	}
	db, err := openDB(path, int(threads))
	if err != nil {
		return err
	}
	defer db.Close()
	st, err := db.Prepare("SELECT i, s, r, b FROM t WHERE id = ?")
	if err != nil {
		return err
	}
	defer st.Close()
	per := n / threads
	checks := make([]uint64, threads)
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
			checks[tid] = check
		}(t)
	}
	wg.Wait()
	ns := time.Since(t0).Nanoseconds()
	var check uint64
	for t := range checks {
		if errs[t] != nil {
			return errs[t]
		}
		check += checks[t]
	}
	report("pool_read", per*threads, ns, check)
	return nil
}

func wVersion() error {
	db, err := sql.Open("sqlite", ":memory:")
	if err != nil {
		return err
	}
	defer db.Close()
	var v string
	if err := db.QueryRow("SELECT sqlite_version()").Scan(&v); err != nil {
		return err
	}
	q, err := db.Query("PRAGMA compile_options")
	if err != nil {
		return err
	}
	var opts []string
	for q.Next() {
		var o string
		if err := q.Scan(&o); err != nil {
			return err
		}
		opts = append(opts, o)
	}
	q.Close()
	fmt.Printf("ok sqlite_version=%s driver=modernc.org/sqlite compile_options=%s\n", v, strings.Join(opts, ","))
	return nil
}

func run(args []string) (int, error) {
	if args[1] == "version" {
		return 0, wVersion()
	}
	if len(args) < 6 {
		return 2, nil
	}
	path := args[2]
	n, _ := strconv.ParseUint(args[3], 10, 64)
	rows, _ := strconv.ParseUint(args[4], 10, 64)
	threads, _ := strconv.ParseUint(args[5], 10, 64)
	var err error
	switch args[1] {
	case "insert_bulk":
		err = wInsertBulk("insert_bulk", path, n)
	case "mem_insert_bulk":
		err = wInsertBulk("mem_insert_bulk", ":memory:", n)
	case "insert_autocommit":
		err = wInsertAutocommit(path, n)
	case "select_pk":
		err = wSelectPK("select_pk", path, n, rows)
	case "mem_select_pk":
		err = wSelectPK("mem_select_pk", ":memory:", n, rows)
	case "scan_raw":
		err = wScan(path, rows)
	case "scan_ref":
		err = wScanRef(path, rows)
	case "aggregate":
		err = wAggregate(path, n, rows)
	case "pool_read":
		if threads == 0 {
			return 2, nil
		}
		err = wPoolRead(path, n, rows, threads)
	default:
		return 3, nil
	}
	return 0, err
}

func main() {
	if len(os.Args) < 2 {
		os.Exit(2)
	}
	rc, err := run(os.Args)
	if err != nil {
		fmt.Fprintf(os.Stderr, "sql error: %v\n", err)
		os.Exit(1)
	}
	os.Exit(rc)
}
