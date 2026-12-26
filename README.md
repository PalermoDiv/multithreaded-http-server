# Multithreaded HTTP Server

An HTTP/1.1 server written in C11 with only libc and pthreads. A fixed thread
pool serves connections from a bounded queue.

**128,000+ requests per second with zero errors** in local load tests on an
Apple M2 ([details](#benchmarks)).

## Features

- Fixed **thread pool** with a bounded queue (mutex and condition variables)
- **Backpressure**: when the queue is full, the server stops accepting instead of using more memory
- Strict HTTP parser written as a pure function, with unit tests
- Keep-alive, pipelining, request bodies, and `Expect: 100-continue`
- Static files with protection against path traversal and symlink escapes
- Graceful shutdown on `SIGINT` and `SIGTERM`
- Live metrics at `/stats`, using C11 atomics
- Its own load generator with latency percentiles

## Quick start

```sh
make
./bin/httpd -p 8080 -t 8
curl -i http://127.0.0.1:8080/hello
```

| Option | Meaning | Default |
|---|---|---|
| `-p` | TCP port (`0` picks a free one) | 8080 |
| `-t` | Worker threads | 8 |
| `-q` | Queue capacity | 1024 |
| `-r` | Static files directory | `./www` |
| `-k` | Keep-alive timeout, in seconds | 5 |
| `-v` | Log every request (slows the server down) | off |

## How it works

```
             accept()               submit(fd)
 clients ──────────────► main thread ──────────► bounded queue
                                                  │   │   │
                                                  ▼   ▼   ▼
                                                workers 1..N
                                    read → parse → route → respond
```

- The **main thread** only accepts connections and puts them in the queue.
- Each **worker** takes one connection and serves all its requests until it closes.
- When the queue is full, the main thread blocks. New clients wait in the
  kernel's backlog, so the server's queue never grows past its limit.
- On shutdown, workers finish requests in progress and drain the queue before exiting.

| File | Responsibility |
|---|---|
| `src/main.c` | Listening socket, signals, accept loop, shutdown |
| `src/threadpool.c` | Thread pool and bounded queue |
| `src/http.c` | HTTP parser and response helpers |
| `src/handlers.c` | Connection loop, routing, endpoints, static files |
| `src/stats.c` | Atomic counters |
| `bench/bench.c` | Load generator |

Code comments are in Spanish.

## Endpoints

| Route | Method | Response |
|---|---|---|
| `/hello` | GET, HEAD | Minimal response, used for benchmarks |
| `/health` | GET, HEAD | `{"status":"ok"}` |
| `/stats` | GET, HEAD | Requests, connections, bytes, status codes, queue length |
| `/sleep?ms=N` | GET, HEAD | Simulates I/O-bound work |
| `/cpu?n=N` | GET, HEAD | Simulates CPU-bound work |
| `/echo` | POST | Returns the request body |
| Anything else | GET, HEAD | Static file |

## Tests

```sh
make test                                     # unit + integration
make debug && ./bin/test_http-asan            # unit tests, ASan + UBSan
HTTPD_BIN=./bin/httpd-asan ./scripts/test.sh  # integration, ASan + UBSan
make tsan
HTTPD_BIN=./bin/httpd-tsan ./scripts/test.sh  # integration, ThreadSanitizer
```

The integration tests need `curl` and `nc`. They cover malformed requests, path
traversal, pipelining, size limits, and graceful shutdown.

## Benchmarks

Apple M2 (8 cores), 32 worker threads, keep-alive connections, `GET /hello`,
three 5-second runs per row, measured on December 25, 2026:

| Connections | Requests per second | p99 latency | Errors |
|---:|---:|---:|---:|
| 8 | 129,000 – 173,000 | 0.11 – 0.24 ms | 0 |
| 32 | 134,000 – 144,000 | 0.57 – 0.98 ms | 0 |

The client and server ran on the same machine and shared its CPU. `/hello` does
almost no work, so these numbers measure the server's own overhead, not a real
application.

```sh
./bin/httpd -t 32 &
./bin/bench -c 32 -d 5 -P /hello
make bench    # sweep from 1 to 32 threads
```

## Limitations

- **An idle keep-alive connection holds a worker.** With 8 threads, 8 idle
  clients make everyone else wait until they time out. The next step is an
  event loop with `epoll` or `kqueue`.
- A client that sends one byte at a time can hold a worker (slowloris).
- No TLS, IPv6, or chunked transfer encoding.
