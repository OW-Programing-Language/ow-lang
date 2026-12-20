# Native runtime

`native-system/Runtime.ow` gives native programs the services other languages
keep in their standard library: background tasks, JSON and YAML, text and
regular expressions, time, files, processes, crypto, SQLite, HTTP (client and
server), WebSocket (client and server), TCP and UDP. POSIX only.

```ow
import "@owsystem/native-system/Runtime.ow"

fn greet(unused int) -> int:
  set reply: http_text("GET", "https://example.com/" + task_payload(), "Accept: text/plain", "")
  call: queue_push("done", http_body(reply))
  return: 0

main:
  call: runtime_start()
  call: ow_rt_spawn(native_callback("greet"), "hello")
  print: queue_pop("done", 10000.0)
```

Link the generated IR with the C files and libraries:

```sh
java -jar OwIDE.jar llvm main.ow main.ll
clang -O2 main.ll native-system/ow_runtime*.c native-system/ow_system*.c \
  $(pkg-config --cflags --libs yaml-0.1 libcurl openssl sqlite3 json-c libpcre2-8) -lm -lpthread -o main
```

## Tasks

- Call `runtime_start()` first, from `main`. `ow_rt_spawn(native_callback("f"), text)`
  runs `fn f(unused int) -> int` in the background; it reads `text` with `task_payload()`.
- `ow_rt_on(name, native_callback("f"))` registers a handler and
  `task_emit(name, text)` starts it, so a library can call functions its user chose.
- Only one task runs OW code at a time. Control moves to another task **only**
  inside a call that waits: sleep, HTTP, WebSocket and socket receives, queue
  pops, process reads. Code between two such calls is atomic, so globals need no
  locks. A value read before a waiting call may be out of date after it.
- WebSocket sends do not yield, so two tasks can send on one socket. Only one
  task may receive on it.
- `queue_push`/`queue_pop` pass text between tasks and wake the waiter.
- SIGINT and SIGTERM set `runtime_stopping()`; the program decides how to stop.

## Who frees what

Most `ptr` results (JSON, blobs, HTTP replies, forms, requests) belong to the
current task and are freed when it ends. Never free them yourself.

- A long-running loop must release each round:
  `set mark: pool_mark()` … `call: pool_release(mark)`.
- A value that outlives the task, such as a global, needs `json_retain`, and
  `json_release` when it is replaced.
- JSON containers hold their own reference, so a child stays valid after its
  parent changes.
- Sockets, WebSockets, databases and processes are closed explicitly, once.

## Limits

| Service | Behaviour |
|---|---|
| HTTP client | http and https, certificates verified, no redirects unless `redirects` is set, never from https to http; 30 s and 16 MiB by default (`timeout_ms`, `max_bytes`) |
| HTTP server | one request per connection, 64 KiB of headers, 10 s to send the request, 128 at a time; chunked bodies are refused; TLS belongs in a reverse proxy |
| WebSocket | whole messages up to 64 MiB; the client needs a libcurl built with WebSocket support (Debian 13 has it) |
| Regular expressions | PCRE2 with its default backtracking limit; an expression that hits it counts as no match |
| Processes | arguments are passed directly, never through a shell |
| Files | writes replace the file in one step, so a crash cannot truncate it |

Text is UTF-8 without NUL; use blobs for other bytes. Failures return `""`,
`-1`, status `0` or `native_null()`, never an exception.

`native-system/runtime_smoke.ow` tests all of this against itself and runs in CI
under AddressSanitizer, UndefinedBehaviorSanitizer and ThreadSanitizer.
