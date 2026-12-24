# C HTTP Server

[![CI](https://github.com/cigdemilgaz/c-http-server/actions/workflows/ci.yml/badge.svg)](https://github.com/cigdemilgaz/c-http-server/actions/workflows/ci.yml)

A small HTTP/1.1 static file server written from scratch in C using the POSIX socket API and pthreads (Linux).

## Features

- Serves static files from `www/` over `GET`
- `200`, `400`, `403`, `404`, `405`, `500` status codes (with `Allow: GET` on `405`)
- One thread per connection, up to 64 concurrent clients (semaphore)
- Mutex-protected `access.log` with control character sanitization
- Rejects `..` path traversal and symlinks (`openat(..., O_NOFOLLOW)`) with `403`
- 5-second total header read deadline to mitigate Slowloris-style clients

## Architecture

```mermaid
flowchart TD
    C[Client] -->|TCP| A["Main thread: accept"]
    A --> S{"Free slot available?<br>semaphore"}
    S -->|yes| T[Client thread]
    S -->|no| W[Wait]
    W --> S
    T --> P[Read and parse request]
    P --> F[Serve www/ file or error response]
    F --> L["access.log<br>mutex"]
    L --> E[Close socket, release slot]
```

## Build and Run

```bash
make
./server          # or ./server 9000
```

The server listens only on `127.0.0.1` and must be run from the project root directory.

## Examples

```bash
curl -i http://127.0.0.1:8080/
curl -i http://127.0.0.1:8080/nonexistent
curl -i -X POST http://127.0.0.1:8080/
```

## Tests

```bash
make test         # requires bash and curl
```

The integration suite (`tests/test.sh`) runs on every push/PR via GitHub Actions and verifies:
- Static file serving (`200`) and query string handling
- Error responses (`400`, `403`, `404`, `405`)
- HTTP parser edge cases (missing/duplicate `Host`, invalid HTTP version, malformed headers, extra request-line tokens)
- Path traversal and symlink escape protection (`403`)
- Large file transfers (128 KB), silent client isolation, and 100 concurrent requests (20 parallel)

## Known Limitations

- No keep-alive; connections are closed after each response.
- No URL decoding (e.g. `%20`).
- A client that reads the response very slowly can hold a slot for a long time, as the send timeout applies per `send` call.
