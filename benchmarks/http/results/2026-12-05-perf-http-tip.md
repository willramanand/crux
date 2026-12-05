> WARNING: host was 33% busy before the run (limit 30%): results are suspect.

`NOISY` = spread above 25% (rerun on a quiet host before trusting that value); a row marked (NOISY) has at least one such value. Latency and throughput come from a closed-loop loadgen (coordinated omission: p99 under overload is understated).

### Throughput (median req/s +- spread %) / p99 latency / server CPU us per request

| proto | endpoint | crux | rust | go |
|---|---|---|---|---|
| h1 | plaintext (NOISY) | 159.0k +-2% / p99 1.41 ms / 13.4 us | 125.2k +-37% NOISY / p99 1.38 ms / 16.3 us | 147.6k +-12% / p99 1.50 ms / 16.6 us |
| h1 | json (NOISY) | 154.8k +-38% NOISY / p99 1.66 ms / 15.3 us | 138.8k +-9% / p99 1.21 ms / 15.4 us | 152.8k +-4% / p99 1.40 ms / 16.8 us |
| h1 | echo1k (NOISY) | 155.8k +-5% / p99 1.74 ms / 13.8 us | 127.8k +-36% NOISY / p99 1.36 ms / 16.1 us | 134.5k +-34% NOISY / p99 1.89 ms / 18.9 us |
| h1 | echo64k | 86.1k +-10% / p99 4.84 ms / 39.1 us | 73.7k +-7% / p99 2.41 ms / 28.8 us | 20.4k +-7% / p99 15.41 ms / 103.3 us |
| h1 | pipe16 (NOISY) | 1407.8k +-7% / p99 0.33 ms / 2.5 us | 406.0k +-76% NOISY / p99 1.31 ms / 8.7 us | 271.0k +-8% / p99 3.77 ms / 11.9 us |
| h1 | c1024 | 108.6k +-0% / p99 25.28 ms / 16.4 us | 94.7k +-4% / p99 28.10 ms / 21.4 us | 109.7k +-6% / p99 25.16 ms / 20.7 us |
| h1 | idle1k | 159.6k +-3% / p99 1.61 ms / 13.7 us | 135.5k +-6% / p99 1.30 ms / 14.9 us | 153.2k +-4% / p99 1.24 ms / 16.7 us |
| h1 | slow50ms | 138.3k +-5% / p99 3.89 ms / 13.5 us | 140.3k +-7% / p99 1.25 ms / 14.2 us | 151.9k +-11% / p99 1.45 ms / 17.0 us |
| h2 | plaintext | 128.9k +-11% / p99 4.01 ms / 25.9 us | 313.8k +-5% / p99 1.37 ms / 9.5 us | 134.5k +-17% / p99 2.63 ms / 21.4 us |
| h2 | json | 134.5k +-8% / p99 3.50 ms / 24.5 us | 300.2k +-2% / p99 1.45 ms / 9.7 us | 137.7k +-20% / p99 2.30 ms / 21.7 us |
| h2 | echo1k | 111.4k +-6% / p99 3.21 ms / 27.3 us | 173.3k +-7% / p99 1.87 ms / 17.6 us | 87.5k +-7% / p99 3.46 ms / 30.7 us |
| h2 | echo64k | 16.6k +-4% / p99 9.61 ms / 190.1 us | 33.2k +-4% / p99 6.75 ms / 94.0 us | 14.4k +-6% / p99 11.89 ms / 201.0 us |
| h3 | plaintext | 31.9k +-19% / p99 26.58 ms / 26.2 us | 211.9k +-6% / p99 1.56 ms / 15.4 us | 129.3k +-8% / p99 2.16 ms / 18.8 us |
| h3 | json (NOISY) | 30.9k +-24% / p99 26.63 ms / 26.0 us | 200.3k +-15% / p99 1.59 ms / 16.0 us | 122.5k +-67% NOISY / p99 2.31 ms / 19.1 us |
| h3 | echo1k (NOISY) | 37.0k +-26% NOISY / p99 26.46 ms / 27.4 us | 160.4k +-8% / p99 1.53 ms / 17.7 us | 82.3k +-4% / p99 3.39 ms / 29.1 us |
| h3 | echo64k (NOISY) | 2.5k +-27% NOISY / p99 107.91 ms / 399.5 us | 5.3k +-5% / p99 89.97 ms / 377.3 us | 2.6k +-17% / p99 55.20 ms / 734.4 us |

### Peak server RSS (MiB, median)

| proto | endpoint | crux | rust | go |
|---|---|---|---|---|
| h1 | plaintext | 6.7 | 8.3 | 20.0 |
| h1 | json | 6.7 | 8.3 | 19.4 |
| h1 | echo1k | 7.0 | 8.5 | 20.0 |
| h1 | echo64k | 14.6 | 16.6 | 39.6 |
| h1 | pipe16 | 7.0 | 7.5 | 22.3 |
| h1 | c1024 | 9.4 | 24.6 | 68.9 |
| h1 | idle1k | 9.8 (1000 idle up) | 21.7 (1000 idle up) | 56.5 (1000 idle up) |
| h1 | slow50ms | 8.4 | 8.8 | 19.2 |
| h2 | plaintext | 8.7 | 8.9 | 21.4 |
| h2 | json | 8.8 | 8.7 | 21.9 |
| h2 | echo1k | 7.5 | 9.3 | 23.6 |
| h2 | echo64k | 10.1 | 15.1 | 64.3 |
| h3 | plaintext | 8.2 | 11.2 | 25.2 |
| h3 | json | 8.3 | 11.2 | 28.3 |
| h3 | echo1k | 8.6 | 11.9 | 24.7 |
| h3 | echo64k | 19.1 | 24.3 | 34.7 |

### Cold metrics

| impl | clean build s | rebuild s | binary KiB |
|---|---|---|---|
| crux | 50.88 | 35.50 | 3070 |
| rust | 20.41 | 6.17 | 3595 |
| go | 6.37 | 0.36 | 11694 |
