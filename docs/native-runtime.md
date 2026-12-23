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
clang -O2 main.ll native-system/ow_runtime{,_data,_net}.c native-system/ow_system*.c \
  $(pkg-config --cflags --libs yaml-0.1 libcurl openssl sqlite3 json-c libpcre2-8) -lm -lpthread -o main
```

### Optional parts

A program that imports one of these also links its C file and library. Nothing else
depends on them.

| Import | Link | Debian package | Service |
|---|---|---|---|
| `Amqp.ow` | `ow_runtime_amqp.c`, `pkg-config librabbitmq` | `librabbitmq-dev` | AMQP 0-9-1 client for RabbitMQ |
| `Mongo.ow` | `ow_runtime_mongo.c`, `pkg-config libmongoc-1.0` | `libmongoc-dev` | MongoDB client |

`native-system/optional_smoke.sh amqp|mongo` builds their tests that way and runs
them against a real server.

## Tasks

- Call `runtime_start()` first, from `main`. `ow_rt_spawn(native_callback("f"), text)`
  runs `fn f(unused int) -> int` in the background; it reads `text` with `task_payload()`.
- Any number of tasks may be started. They run on up to 400 threads (sleeping ones
  not counted), in the order they were started; more tasks wait for a free thread.
- `ow_rt_on(name, native_callback("f"))` registers a handler and
  `task_emit(name, text)` starts it, so a library can call functions its user chose.
- Only one task runs OW code at a time. Control moves to another task **only**
  inside a call that waits: sleep, HTTP, WebSocket and socket receives, queue
  pops, process reads. Code between two such calls is atomic, so globals need no
  locks. A value read before a waiting call may be out of date after it.
- WebSocket sends do not yield, so two tasks can send on one socket. Only one
  task may receive on it. `ws_name(socket, "x")` lets other tasks find it with
  `ws_named("x")` until it is closed.
- `queue_push`/`queue_pop` pass text between tasks and wake the waiter.
- SIGINT and SIGTERM set `runtime_stopping()`; the program decides how to stop.

## Voice

`Voice.ow` sends Opus audio over encrypted RTP as Discord's voice servers expect
it: address discovery, `aead_aes256_gcm_rtpsize` and
`aead_xchacha20_poly1305_rtpsize`, and the DAVE end-to-end encryption of a
member that joins by invitation. A thread of its own sends one packet every
20 ms, so busy OW code does not disturb the sound.

`voice_feed` takes Ogg Opus in pieces of any size, for example from
`ffmpeg -c:a libopus -frame_duration 20 -f ogg pipe:1`. DAVE here trusts the
voice gateway: it does not check the identity of the other members.

`VoicePeer.ow` with `ow_runtime_voice_peer.c` is the receiving side, for tests.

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
| TCP | `tcp_listen`/`tcp_accept` for servers; `sock_error()` tells why this task's last socket call failed; `net_lookup` gives a host's numeric addresses, so a program can check one and connect to exactly that; `sock_relay` copies both ways between two connections |
| Regular expressions | PCRE2 with its default backtracking limit; an expression that hits it counts as no match |
| Processes | arguments are passed directly, never through a shell; stderr is dropped (0), merged into the output (1) or kept for `proc_errors` (2) |
| Files | writes replace the file in one step, so a crash cannot truncate it |

## RabbitMQ

```ow
set link: amqp_connect("amqps://user:password@host/vhost", 30000)
call: amqp_exchange(link, "chat", "fanout", "")
set queue: amqp_queue(link, "", "exclusive auto-delete")
call: amqp_bind(link, queue, "chat", "")
call: amqp_consume(link, queue, 1, 0)
while: amqp_receive(link, -1.0) == 1
  print: amqp_text(link)
```

- Several tasks may publish on one connection; only one may receive on it.
- Heartbeats (10 s, `?heartbeat=` in the URL) are answered in the background, also
  while no task uses the connection.
- When the connection is lost, or the server refuses a request, calls fail and
  `amqp_receive` returns -1. `amqp_error` tells why. `amqp_reconnect` connects the
  same handle again; declare queues and consumers again after it.
- `amqp_shutdown` ends a connection that other tasks may still hold; `amqp_close`
  also frees the handle.
- With `auto_ack` 1 messages wait in memory until received. Use 0 with a `prefetch`
  and `amqp_ack` when none may be lost or when they arrive faster than you handle them.
- `amqps` verifies the certificate; `?cacertfile=` names a private authority,
  `certfile` and `keyfile` a client certificate.

## MongoDB

Documents are JSON values in MongoDB's extended form (`mongo_date` makes a date).
A handle is a connection pool that any task may use. Calls return `native_null()` or
-1 on failure and `mongo_error()` tells why.

Text is UTF-8 without NUL; use blobs for other bytes. Failures return `""`,
`-1`, status `0` or `native_null()`, never an exception.

`native-system/runtime_smoke.ow` tests all of this against itself and runs in CI
under AddressSanitizer, UndefinedBehaviorSanitizer and ThreadSanitizer.
