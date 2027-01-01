# Networking, HTTP, JSON, Encoding & Crypto

## `std.json` — Arena DOM, Streaming Writer & Reflection Encode
```tinoc
import std.mem;
import std.json;

mut arena = mem.Arena.create(mem.kb(64));
defer arena.destroy();

// Arena rolls back automatically on any parse error (including TrailingTokens):
let doc = try json.parse(&mut arena, "{\"ok\":true,\"nums\":[1,2]}");
let ok: bool = doc.get_bool("ok").unwrap_or(false);
let nums = doc.get("nums").unwrap().as_array(); // use as_array / as_object
let _ = ok;
let _ = nums;

// Reflection encode any struct:
mut s = json.encode(my_struct);
defer s.deinit();
```
- Hardened limits: `DEFAULT_MAX_DEPTH = 128`, `HARD_MAX_DEPTH = 512`, `MAX_WRITE_DEPTH = 512`, strict UTF-8 validation, and `JsonWriter.init()`/`init_in(alloc)` + `deinit()`.

## `std.net` (POSIX, IPv4-Only)
- `Ipv4Addr.parse("127.0.0.1")`, `SocketAddrV4.parse("127.0.0.1:8080")`, `resolve_ipv4(host, port)` (rejects embedded NULs).
- `TcpListener.bind("127.0.0.1", 8080)` (or `bind_addr`) -> `accept()`, `local_port()`, `close()`.
- `TcpStream.connect("127.0.0.1", 8080)` (or `connect_addr`) -> `read`, `read_exact`, `read_all_limit(max)`, `write_all`, `set_read_timeout_ms`, `set_write_timeout_ms`, `set_nodelay`, `shutdown_write`/`shutdown_both`, `close()`.
- `UdpSocket.bind(...)` -> `send_to`, `recv_from`, `set_read_timeout_ms`, `close()` *(no `connect` receiver proc)*.

## `std.http` (HTTP/1.1 Only, No TLS)
- `Url.parse(raw)`: supports `http://`, `https://`, `ws://`, `wss://`, RFC 3986 `userinfo@`, and validated bracketed IPv6 literals (`[::1]:8080`).
- `Headers.init()` + `deinit()`, `Request`, `Response`, `MultipartBuilder`, `parse_request`, `parse_response`, `decode_chunked`.
- `Client.init().with_timeout_ms(5000).get("http://...")` / `post_json(url, body)` (plain HTTP/1.1 over IPv4 TCP, ~64 MiB cap; `https://` returns `HttpErr.UnsupportedScheme`).

## `std.encoding` & `std.crypto`
- `std.encoding`: `hex` (`encode_to_string`, `decode_to_vec`), `base64` (`encode_to_string`, `encode_url_nopad_to_string`, `decode_to_vec`), `url` (`encode_component`, `encode_query`, `decode`).
- `std.crypto.{sha256,sha1,hmac,random}`: `Sha256`, `Sha1`, `HmacSha256`, `ct_eq`, `fill_bytes` (`/dev/urandom`).
- `Sha256.final()` and `Sha1.final()` are **idempotent** (operate on a copy; safe to call multiple times or continue updating).
- **Beta caveat**: `std.crypto` is pure-Tinoc unaudited beta code; `Sha1` is legacy-only.
