# degitx::tls

TLS 1.2 and 1.3 clients and servers over any `net::Stream` (usually a `TcpSocket`), verified
against the operating system's root certificates. The component is optional: it is built with
OpenSSL 3 (`DEGITX_WITH_OPENSSL=ON`, vcpkg feature `tls`), and `<degitx/config.hpp>` defines
`DEGITX_HAS_TLS`. A project that embeds libdegitx may define the targets `OpenSSL::SSL` and
`OpenSSL::Crypto` itself; `find_package(OpenSSL 3.0)` is called when it has not.
Design decisions: [ADR 0010](../adr/0010-tls.md). Transport: [net](net.md).

| Header | Contents |
|---|---|
| `context.hpp` | `Context`, `ClientOptions`, `ServerOptions`, `Version` |
| `trust_store.hpp` | `TrustStore` |
| `stream.hpp` | `Stream<Next>` |
| `tls.hpp` | all of the above |

## Usage

```cpp
// Once, at startup: loads the system's roots (blocking, milliseconds).
DEGITX_TRY_ASSIGN(tls::Context client, tls::Context::client({.alpn = {"http/1.1"}}));

// Per connection.
async::Task<Result<std::string>> get(async::ThreadPool& pool, tls::Context context) {
    DEGITX_CO_TRY_ASSIGN(net::TcpSocket tcp, co_await net::connect(pool, "example.com", 443));
    DEGITX_CO_TRY_ASSIGN(auto stream, co_await tls::Stream<net::TcpSocket>::connect(
                                          context, std::move(tcp), "example.com"));
    DEGITX_CO_TRY(co_await stream.write_all("GET / HTTP/1.0\r\nHost: example.com\r\n\r\n"));
    std::string response;
    std::array<std::byte, 16384> buffer;
    while (true) {
        DEGITX_CO_TRY_ASSIGN(std::size_t n, co_await stream.read_some(buffer));
        if (n == 0) {
            co_return response;          // stream.truncated(): ended without close_notify
        }
        response.append(reinterpret_cast<const char*>(buffer.data()), n);
    }
}

// A server.
DEGITX_TRY_ASSIGN(std::string chain, sys::read_file("server.crt"));   // leaf, intermediates
DEGITX_TRY_ASSIGN(std::string key, sys::read_file("server.key"));
DEGITX_TRY_ASSIGN(tls::Context server, tls::Context::server({
    .certificate_chain_pem = chain, .private_key_pem = key}));
...
DEGITX_CO_TRY_ASSIGN(net::TcpSocket tcp, co_await listener.accept());
DEGITX_CO_TRY_ASSIGN(auto stream, co_await tls::Stream<net::TcpSocket>::accept(server, std::move(tcp)));
```

Wrap the whole exchange in `async::with_timeout`. A handshake with a silent peer otherwise
waits as long as the transport does.

## Contexts

A `Context` holds what many connections share:
- the role;
- the minimum protocol version: TLS 1.2, or `Version::tls13`;
- for a client: the roots to trust and whether to verify at all;
- for a server: the certificate chain and private key, as PEM text;
- ALPN names.

A context is immutable once made, cheap to copy, and usable from any thread. Renegotiation and
compression are always off. The cipher suites are OpenSSL's defaults.

**Client options.**
- `trust`: `nullptr` means the system's roots.
- `verify_peer`: `false` is for tests only.
- `alpn`: the protocols to offer, most preferred first.

**Server options.**
- `certificate_chain_pem`: the leaf certificate first, then the intermediates.
- `private_key_pem`: an unencrypted key.
- `alpn`: the server's preference order wins. A client that offers none of them gets no
  protocol, and the connection proceeds without ALPN.

**Errors when a context is made.**
- `parse_error`: unreadable PEM.
- `invalid_argument`: a key that does not match its certificate, an ALPN name that is empty or
  longer than 255 bytes, or an empty trust store.
- `not_found`: a system without roots.

## Trust stores

`TrustStore::system()` loads the operating system's roots:

| OS | Source |
|---|---|
| Windows | the ROOT system store. Windows fetches missing roots on demand, so a root no Windows program has used yet can be absent |
| macOS | the Security framework's system anchors |
| Android | `/apex/com.android.conscrypt/cacerts` on Android 14+, else `/system/etc/security/cacerts`. User-installed CAs are not visible to apps |
| Linux | `$SSL_CERT_FILE` / `$SSL_CERT_DIR` if set, else the first distribution bundle found (`/etc/ssl/certs/ca-certificates.crt`, `/etc/pki/tls/certs/ca-bundle.crt`, …), else the certificate directories |
| iOS | not supported yet |

To add certificates, use `add_pem`, which reads every `CERTIFICATE` block and ignores the text
around them, or `add_der`. A malformed input adds nothing. Copies share the parsed
certificates.

## Streams

`Stream<Next>::connect(context, transport, host)` and `accept(context, transport)` take over a
connected transport and complete the handshake. The host is used in two ways:
- **A DNS name** is sent as SNI and must appear among the certificate's DNS names. Wildcards
  match one whole label only.
- **An IP literal** (`127.0.0.1`, `::1`) is checked against the certificate's IP addresses, and
  no SNI is sent.

The stream models `net::Stream`, so protocol code written for TCP runs over it unchanged:
`read_some`, `write_all`, and `shutdown()`, which sends `close_notify`. After the handshake you
can query:
- `alpn()`, the negotiated protocol;
- `version()`;
- `server_name()`, the client's SNI, on the server side.

**Rules.**
- A stream uses its transport's loop.
- One task may read while another writes. Ciphertext from both leaves in order under an
  internal lock.
- Operations are cancellable, and the stream and buffers must outlive them.
- Plaintext is encrypted in pieces of 64 KiB, so a large `write_all` never buffers more than
  that as ciphertext.

**Failures.**

| Failure | Category |
|---|---|
| certificate verification | `permission_denied`, with the reason ("certificate has expired", "hostname mismatch", …) |
| a peer that is not TLS, or a corrupted record | `protocol_error`, with OpenSSL's error as native code (`ErrorDomain::openssl`) |
| the peer hangs up during the handshake | `connection_reset` |
| transport failures | passed through |

Any failure leaves the stream unusable, and later operations return `invalid_state`. The
exception is a read cancelled, or timed out, while it waits for data: nothing was consumed, and
reading may continue.

**The end of the stream.** `read_some` returns 0 when the peer sends `close_notify`, and also
when the transport ends without it. `truncated()` tells the two apart: many servers close
without `close_notify`. Protocols that frame their data detect a cut themselves.

## Performance

MSVC x64 release, one loop thread running both ends; measured with `degitx_bench_tls`.

| Operation | TLS | plain TCP |
|---|---|---|
| connect + full TLS 1.3 handshake (P-256, X25519) | ~1.0 ms | 0.11 ms (connect only) |
| 32-byte ping round trip | 21.5 µs | 15 µs |
| bulk transfer | 1.22 GiB/s | 4.3 GiB/s |

The bulk figure includes encryption and decryption on the same thread.

## Tests

Certificates are made at run time with OpenSSL: a CA and leaves with chosen names and validity
periods. Nothing that can expire is stored in the repository.

Over loopback, the tests cover:
- handshakes and echo;
- verification by name and by IP address, and the absence of SNI for addresses;
- rejection of another name, another address, an untrusted issuer and an expired certificate;
- verification switched off;
- ALPN, with and without a common protocol;
- TLS 1.3 only;
- full-duplex transfer of megabytes;
- truncation, a cancelled read that resumes, a peer that is not TLS, a hang-up during the
  handshake, and a stream that stays failed;
- loading the system roots.
