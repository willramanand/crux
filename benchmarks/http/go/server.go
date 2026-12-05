// HTTP bench server twin (Go): same routes as ../crux/server.cx and ../rust/src/main.rs.
//
//	http_bench_go <h1|h2|h3> <cert.pem> <key.pem>
//
// h1 = plaintext HTTP/1.1 (net/http), h2 = HTTP/2 over TLS ALPN "h2" (net/http), h3 = HTTP/3 over
// QUIC (quic-go/http3). Binds 127.0.0.1:0, prints "READY <port>", serves until killed.
// Thread count: run.py sets GOMAXPROCS to the same value it passes the Rust server.
package main

import (
	"crypto/tls"
	"encoding/json"
	"fmt"
	"io"
	"net"
	"net/http"
	"os"
	"time"

	"github.com/quic-go/quic-go"
	"github.com/quic-go/quic-go/http3"
)

type message struct {
	Message string `json:"message"`
}

var helloBody = []byte("Hello, World!")

func handler() http.Handler {
	mux := http.NewServeMux()
	mux.HandleFunc("GET /plaintext", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "text/plain; charset=utf-8")
		w.Write(helloBody)
	})
	mux.HandleFunc("GET /slow", func(w http.ResponseWriter, r *http.Request) {
		time.Sleep(50 * time.Millisecond)
		w.Header().Set("Content-Type", "text/plain; charset=utf-8")
		w.Write(helloBody)
	})
	mux.HandleFunc("GET /json", func(w http.ResponseWriter, r *http.Request) {
		b, _ := json.Marshal(message{Message: "Hello, World!"})
		w.Header().Set("Content-Type", "application/json; charset=utf-8")
		w.Write(b)
	})
	mux.HandleFunc("POST /echo", func(w http.ResponseWriter, r *http.Request) {
		b, err := io.ReadAll(io.LimitReader(r.Body, 1<<20))
		if err != nil {
			http.Error(w, "bad body", http.StatusBadRequest)
			return
		}
		w.Header().Set("Content-Type", "application/octet-stream")
		w.Write(b)
	})
	return mux
}

func ready(port int) {
	fmt.Printf("READY %d\n", port)
	os.Stdout.Sync()
}

func fail(code int, err error) {
	fmt.Fprintln(os.Stderr, err)
	os.Exit(code)
}

func main() {
	if len(os.Args) < 4 {
		fmt.Fprintln(os.Stderr, "usage: http_bench_go <h1|h2|h3> <cert.pem> <key.pem>")
		os.Exit(2)
	}
	cert, err := tls.LoadX509KeyPair(os.Args[2], os.Args[3])
	if err != nil {
		fail(3, err)
	}
	h := handler()
	switch os.Args[1] {
	case "h1":
		ln, err := net.Listen("tcp", "127.0.0.1:0")
		if err != nil {
			fail(10, err)
		}
		ready(ln.Addr().(*net.TCPAddr).Port)
		srv := &http.Server{Handler: h}
		fail(11, srv.Serve(ln))
	case "h2":
		ln, err := net.Listen("tcp", "127.0.0.1:0")
		if err != nil {
			fail(20, err)
		}
		ready(ln.Addr().(*net.TCPAddr).Port)
		srv := &http.Server{
			Handler:   h,
			TLSConfig: &tls.Config{Certificates: []tls.Certificate{cert}, NextProtos: []string{"h2"}},
			// Receive windows pinned to 1 MiB per stream / 2 MiB per connection: same as hyper (set
			// explicitly) and std::http::h2 in the Crux server; see README.
			HTTP2: &http.HTTP2Config{MaxReceiveBufferPerStream: 1048576, MaxReceiveBufferPerConnection: 2097152},
		}
		fail(21, srv.ServeTLS(ln, "", ""))
	case "h3":
		udp, err := net.ListenUDP("udp", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1), Port: 0})
		if err != nil {
			fail(30, err)
		}
		ready(udp.LocalAddr().(*net.UDPAddr).Port)
		srv := &http3.Server{
			Handler:    h,
			TLSConfig:  http3.ConfigureTLSConfig(&tls.Config{Certificates: []tls.Certificate{cert}}),
			QUICConfig: &quic.Config{MaxIncomingStreams: 1024},
		}
		fail(31, srv.Serve(udp))
	default:
		os.Exit(6)
	}
}
