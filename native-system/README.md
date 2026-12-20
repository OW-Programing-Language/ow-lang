# OW native system ABI (experimental, Linux first)

This library exposes capabilities through the existing LLVM C FFI. It is not a JVM extension and is not an implicit dependency of every compiled program.

| Capability | Implementation |
|---|---|
| Secure random | OpenSSL RAND_bytes, rejection sampling |
| YAML | libyaml document nodes, bounded input |
| HTTP/TLS | libcurl, HTTPS only, certificate and hostname verification, bounded body/time |
| WebSocket | libcurl connect-only WSS, nonblocking frame polling, runtime feature detection |
| Database | SQLite prepared statements and bound parameters |

Import System.ow and link the generated LLVM IR against the native source and dependencies. For Ubuntu: install clang, pkg-config, libyaml-dev, libcurl4-openssl-dev, libssl-dev, libsqlite3-dev.

~~~sh
java -jar target/OwIDE.jar llvm native-system/smoke.ow /tmp/ow-system.ll
clang /tmp/ow-system.ll native-system/ow_system.c $(pkg-config --cflags --libs yaml-0.1 libcurl openssl sqlite3) -o /tmp/ow-system
/tmp/ow-system
~~~

Opaque pointers have explicit owners. Close each exactly once; borrowed text pointers are valid only until the owning object changes or is destroyed. Use native_string_copy (or system_text for an optional value) before that point. The text ABI does not support embedded NUL or arbitrary binary data. YAML node IDs are scoped to a document; scalar text requires application-level type/schema validation. Do not recursively traverse untrusted aliases without a depth limit. The HTTP API is synchronous; no retries, redirects, authorization forwarding or Discord rate-limit logic. WebSocket support requires a curl build with WSS enabled, and its API exposes frames/chunks rather than a complete message or reconnect protocol. ow_sys_ws_open_header(url, "Name: value") sends one extra request header on the upgrade, for services that authenticate the handshake with an API key; header names must be visible ASCII and values must not contain CR or LF. SQLite status codes are the upstream codes (OK=0, ROW=100, DONE=101). Other databases are not yet implemented.

The interpreter now independently exposes yaml_load(path), yaml_parse(text), secure_rand(bound) and value_kind(value). These are general language builtins, not application extensions. The native FFI surface is separate for now; automatic cross-backend lowering of YAML values, JSON, clocks, and high-level HTTP/DB abstractions remains work in progress.

The smoke test checks local YAML, randomness, prepared SQLite parameters, managed C-string copying, network initialization and HTTPS-only rejection. It does not claim successful live HTTPS or WebSocket exchange.

## Phase 2 generic native services (POSIX)

Import Extra.ow and additionally link ow_system_extra.c and json-c (Ubuntu: libjson-c-dev). Provides bounded text file reads, exclusive first-run writes, directory creation, environment access, integer formatting/parsing, monotonic clock, IANA-zone local date, UTC timestamp, strict JSON parsing/quoting, and bounded sleep. JSON roots are owned; children borrow root lifetime. Owned text results must be freed with ow_sys_free or system_owned_text. The timezone function temporarily modifies the process TZ, so use only in the single-threaded native execution model. No application-specific logic or JVM runtime is involved. Windows compatibility and full high-level language lowering are not included.

## Runtime.ow

Tasks, HTTP server and client, WebSocket, JSON, text, crypto, files and processes for complete native programs: see [docs/native-runtime.md](../docs/native-runtime.md).
