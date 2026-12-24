# C HTTP Server

A small HTTP/1.1 static file server written from scratch in C using the POSIX socket API and pthreads (Linux).

## Features

- Serves static files from `www/` over `GET`
- `200`, `400`, `403`, `404`, `405` status codes
- One thread per connection, up to 64 concurrent clients (semaphore)
- Mutex-protected `access.log` with control character sanitization
- Rejects paths containing `..`, enforces socket timeouts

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

## Known Limitations

- No keep-alive; connections are closed after each response.
- No URL decoding (e.g. `%20`).
- Symlinks inside `www/` are resolved with `realpath()` and rejected with `403` if they point outside `www/`.
- Requests have a 5-second total header read deadline to mitigate Slowloris-style clients.
