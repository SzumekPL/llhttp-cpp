<p align="center">
  <img width="541" src="docs/logo.svg" alt="llhttp-cpp: http parsing for modern C++">
</p>

<p align="center">
  <img src="https://img.shields.io/badge/C%2B%2B-17%20%7C%2023-0ea5e9?style=flat-square" alt="C++17 and C++23">
  <img src="https://img.shields.io/badge/llhttp-9.5.0-84cc16?style=flat-square" alt="llhttp 9.5.0">
  <img src="https://img.shields.io/badge/wrapper-one%20header-0ea5e9?style=flat-square" alt="the wrapper is one header">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-3fb950?style=flat-square" alt="MIT license"></a>
</p>

<p align="center">
  <a href="#-quick-start">Quick start</a> ·
  <a href="#-api">API</a> ·
  <a href="#-errors">Errors</a> ·
  <a href="#-differences-from-the-c-api">Differences from C</a>
</p>

<h1></h1>

<img align="right" width="50%" src="docs/typed.svg" alt="The same job: 28 lines in C, 4 with llhttp-cpp">

**The llhttp you know, without the pain of C.**

A small C++17/C++23 wrapper for [llhttp](https://github.com/nodejs/llhttp) 9.5.0, the HTTP/1.x parser from Node.js. You give bytes cut in any way, you get whole messages.

- **Easy:** no callbacks, you read one whole message after another.
- **Safe:** strict mode and limits are on by default, against request smuggling and too much data.
- **Clear:** errors are values (`std::expected`) with the place in the stream, or exceptions with `llhttp::orThrow`.
- **Small:** one header, C++17 or C++23.

<br clear="right">

## 🚀 Quick start

### Step 1. Add it to your project

<details>
<summary><b>As a subfolder</b></summary>
<br>

```cmake
add_subdirectory(llhttp-cpp)
target_link_libraries(my_app PRIVATE llhttp_cpp::llhttp_cpp)
```

</details>

<details>
<summary><b>As an installed package</b></summary>
<br>

First `cmake --install build --prefix <folder>`, then:

```cmake
find_package(llhttp_cpp CONFIG REQUIRED) # with -DCMAKE_PREFIX_PATH=<folder>
target_link_libraries(my_app PRIVATE llhttp_cpp::llhttp_cpp)
```

The install puts `llhttp.h`, the library and the two C++17 headers in `llhttp_cpp` subfolders, so it does not overwrite the files of a system llhttp.

</details>

### Step 2. Use it

```cpp
#include <iostream>
#include <llhttp.hpp>

int main()
{
    // Pieces as they come from a socket: a header cut in half, two requests in one piece.
    const std::string_view pieces[] = {"POST /a HTTP/1.1\r\nHost: exam", "ple.com\r\nContent-Length: 5\r\n\r\nhel",
                                       "loGET /b HTTP/1.1\r\nHost: example.com\r\n\r\n"};
    llhttp::Parser parser(llhttp::Type::Request); // one for each connection
    for (const std::string_view piece : pieces) {
        llhttp::Input in = piece;
        for (;;) {
            const auto message = parser.read(in); // takes from `in` what it has read
            if (!message) {
                std::cerr << message.error().message << '\n'; // answer 400 and close the connection
                return 1;
            }
            if (!*message)
                break; // needs the next piece
            const llhttp::Message& m = **message;
            std::cout << m.method << ' ' << m.url << ' ' << m.values("host").at(0) << ' ' << m.body << '\n';
        }
    }
    if (const auto end = parser.finish(); !end) { // the connection is closed: was anything cut?
        std::cerr << end.error().message << '\n';
        return 1;
    }
}
```

With exceptions (`orThrow` throws `std::system_error`) the same loop is:

```cpp
void received(llhttp::Parser& parser, llhttp::Input in)
{
    while (const std::optional<llhttp::Message> m = llhttp::orThrow(parser.read(in)))
        answer(*m);
}
```

Step by step, when the body is too big to keep in memory, or when you must answer before it:

```cpp
void upload(llhttp::Parser& parser, llhttp::Input in, std::ostream& file)
{
    for (;;) {
        switch (llhttp::orThrow(parser.next(in))) {
        case llhttp::Event::NeedInput: return;
        case llhttp::Event::Head: // the method, url and headers are here; the body is not read yet
            if (!parser.message().values("expect").empty())
                send("HTTP/1.1 100 Continue\r\n\r\n");
            break;
        case llhttp::Event::Body: file << parser.message().body; break; // the next piece of the body
        case llhttp::Event::End: send("HTTP/1.1 204 No Content\r\n\r\n"); break;
        }
    }
}
```

## 📖 API

Everything is in the namespace `llhttp`. `Result<T>` is `std::expected<T, llhttp::Error>`.

| Function | What it does |
|---|---|
| `Parser(type, options = {})` | a parser of one direction of one connection: `Type::Request`, `Type::Response` or `Type::Both` (the first message decides) |
| `read(in)` | the next whole message, or `nullopt` when data is missing; call it until `nullopt` |
| `next(in)` | the same in steps: `Event::Head`, `Body`, `End`, and `NeedInput` when data is missing |
| `message()` | what `next` has already read of the current message |
| `finish()` | the end of the connection: gives a response whose body ends together with it, and a cut message is an error |
| `refuseUpgrade()` | server: you answered an `upgrade` with a normal response, and HTTP goes on |
| `responseTo(method)` | client: the method of the request to which the next response will come |

`Message` has the fields: `type`, `method`, `url`, `status`, `reason`, `protocol`, `versionMajor`, `versionMinor`, `headers` (in order, with repeated ones), `body`, `trailers`, `keepAlive`, `upgrade`, `needsEof`. `values(name)` gives the values of all headers with this name, in any case.

The input can be any `std::string`, `std::string_view`, string literal, or a `std::vector`, `std::array` or `span` of bytes, without a cast. A plain `char*` pointer does not compile: use `std::string_view(p, n)`. The parser does not keep pointers to this data, after the function returns you can overwrite the buffer.

- **Several messages in one buffer**: `read` gives them one by one and leaves the rest in `in`. To make a break, just do not call it again.
- **`keepAlive`**: `false` means that you must close the connection after this message. The next data is `errc::closed_connection`.
- **`upgrade`** (WebSocket, CONNECT): what is left in `in` already belongs to another protocol. A server that does not know it answers in the normal way and calls `refuseUpgrade()`; without this every request with `Upgrade: h2c` would end the connection.
- **`responseTo("HEAD")`**: a response to HEAD has `Content-Length`, but has no body. Without this call the parser takes the next response for the body. `responseTo("CONNECT")`: after a 2xx response a tunnel starts. It works for one response, so call it before each one that needs it.
- **`needsEof`**: a response without a given length ends together with the connection. Only `finish()` gives it, and you cannot check if it is complete.

You can only move the object. Do not use one object from two threads at the same time.

## 📏 Sizes: limits by default

llhttp has none. Here they are in `Options` and work by default:

| Field | Default | What it counts |
|---|---|---|
| `maxHead` | 64 KiB | the url, the text of the status, names and values of headers, trailers and chunk extensions in one message |
| `maxHeaders` | 100 | headers and trailers together |
| `maxBody` | 8 MiB | the body from `read` and `finish`; `next` gives it in pieces and does not count |

Bytes that llhttp skips do not count: empty lines before a request, spaces before a value, zeros at the start of a chunk size. They take no memory, but the server itself must have a time limit for a request.

## 🔒 Security: request smuggling

When a proxy and a server read the same bytes in different ways, a client can hide a second request in the first one (request smuggling). By default, without any option, these are errors:

- `Content-Length` together with `Transfer-Encoding`, in any order, also in trailers,
- a second `Content-Length`, even with the same value; a sign, a comma, a space inside, a number from 2^64,
- a request in which `chunked` is not the last encoding or appears twice,
- a space before the colon, a value in several lines, a space before the first header,
- CR alone or LF alone as a line end, a NUL byte and other control characters in a value,
- a chunk size with a space, `0x`, a sign or from 2^64, no CRLF after the data of a chunk,
- data after a message with `Connection: close`.

llhttp does **not** check this, so your code must do it:

- no `Host` header and two `Host` headers (check `values("host").size() == 1`), and that `Host` matches the url,
- `Transfer-Encoding` in HTTP/1.0 (RFC 9112 says that such a message is wrong),
- the url: `..`, `%00` and all the rest pass without changes,
- the version: `HTTP/2.0`, `HTTP/0.9` and a request without a version (`GET /`) also pass, and in place of `HTTP` also `RTSP` and `ICE` (the field `protocol`),
- several spaces between the method, the url and the version, and empty lines before a request.

`Options::lenient` turns on modes that let broken data pass. Each one weakens this protection, so turn them on only for a sender that you know:

| Option | What it lets pass |
|---|---|
| `headers` | any bytes in a value (after such a byte LF alone ends the line), a value in several lines, `Content-Length : 5`, a space before the first header, CR alone after an empty value |
| `headerValueRelaxed` | control characters in a value except NUL, CR and LF; the mildest one |
| `chunkedLength` | `Content-Length` together with `Transfer-Encoding`; chunked wins |
| `transferEncoding` | requests with two `chunked`, or those in which it is not the last; the body is then everything to the end of the connection |
| `version` | any version of two digits, e.g. `HTTP/9.9` |
| `keepAlive` | next messages after `Connection: close` and after HTTP/1.0 |
| `dataAfterClose` | other data in this place; it disappears without a trace |
| `optionalLfAfterCr` | CR alone as a line end, but not after the value of a header |
| `optionalCrBeforeLf` | LF alone as a line end; after the request line and after a chunk size llhttp 9.5.0 then wants a second LF and takes for it the empty line that ends a request without headers |
| `optionalCrlfAfterChunk` | no line end after the data of a chunk |
| `spacesAfterChunkSize` | spaces after a chunk size |

## 🚨 Errors

`Error` has a `code` (`std::error_code`), a `message` (`byte 4: Invalid method encountered`, the text from llhttp) and an `offset`: how many bytes from the start of the stream the parser read before it stopped (at the wrong byte or just after it).

`llhttp::errc` has the values `HPE_*` from C, e.g. `errc::invalid_method`, and two of its own:

| Code | When |
|---|---|
| `errc::head_too_large` | over `maxHead` or `maxHeaders`; a server answers 431 |
| `errc::body_too_large` | over `maxBody`; a server answers 413 |
| `errc::invalid_eof_state` | the stream ended in the middle of a message |
| `errc::paused_upgrade` | a call after a message with `upgrade` |
| `errc::paused_h2_upgrade` | the client speaks HTTP/2 at once: these bytes are the start of an HTTP/2 connection |
| `errc::closed_connection` | data after the last message or a call after `finish()` |
| `std::errc::invalid_argument` | an object after a move |

The first error is final: every later call gives the same one. `read` first gives the messages from before the error. `std::bad_alloc` also ends the work of the parser: after it there is `std::errc::not_enough_memory`.

## 🔍 Differences from the C API

These differences from C are there on purpose:

<details>
<summary><b>Show all 12 differences</b></summary>
<br>

1. Names and values of headers, the url and the body are joined. C gives them in pieces that depend on how the data was cut.
2. Trailers are separate. C gives them with the same callbacks as headers, so it is easy to let them overwrite something.
3. A value has no spaces at the end. C leaves them (`"close "`).
4. An error is final also for `finish()`. After an error `llhttp_finish` returns `HPE_OK`.
5. `finish()` after a whole message is not an error. In a pause after `on_message_complete` C then says `HPE_INVALID_EOF_STATE`.
6. An empty piece changes nothing. In C `llhttp_execute(p, NULL, 0)` (e.g. `data()` of an empty vector) in the middle of a url or a header loses its start and then gives the callback a `NULL` pointer with a huge length.
7. After a refused CONNECT with a body there is an error. C reads this body as the next request.
8. A request in which `chunked` is not the last encoding is an error also with `Upgrade` and with the option `chunkedLength`. C does not check it then, and the body of such a request can pass for the next request.
9. A 1xx response never has a body, as RFC 9112 says. C reads it from 104 up and eats the start of the real response. When a 1xx has `Connection: close` or is in HTTP/1.0, C no longer accepts the real response; here it is read.
10. `upgrade` is set also after a 101 response without the headers `Upgrade` and `Connection`. C then stops, but `llhttp_get_upgrade` returns 0.
11. With the option `keepAlive` the length of a skipped body (304, HEAD) does not break the next message. C adds the digits of the new `Content-Length` to the old one: after 1 and 2 it reads 12 bytes.
12. There are limits (see above).

</details>

## 🔧 For developers

<details>
<summary><b>Build and test</b></summary>
<br>

You need CMake 3.24 or newer, a C++17 compiler (MSVC 2022, GCC, Clang) and Git. CMake downloads llhttp (git, the release tag from the first `GIT_TAG` in `CMakeLists.txt`) and builds only the static library. It also downloads two headers that replace missing types in C++17: [tl::expected](https://github.com/TartanLlama/expected) v1.3.1 and [span-lite](https://github.com/martinmoene/span-lite) v0.11.0. C++23 does not use them.

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
```

```powershell
cmake --build build --config Release
```

```powershell
ctest --test-dir build -C Release --output-on-failure
```

</details>

<details>
<summary><b>CI</b></summary>
<br>

- **CI** (`.github/workflows/ci.yml`) builds the project and runs the tests on every push to `main` and every PR: GCC and Clang on Ubuntu, MSVC on Windows, in Debug and Release (C++23), GCC in C++17, and GCC with ASan and UBSan (leaks, double free, access outside a buffer, undefined behavior). After the tests it installs the package and builds `test/consumer` with `find_package`, like another project would.
- **Upstream** (`.github/workflows/upstream.yml`) checks every Monday if there is a newer llhttp release tag. If yes, it updates the first `GIT_TAG`, builds, runs the tests and opens an issue `Upstream <tag>: tests passed/failed` with the result and a ready change for `CMakeLists.txt` (one issue for each release). You can also start it by hand (Actions → Upstream → Run workflow).

</details>

## 🚧 Limits

- Not supported: making HTTP messages, taking a url apart, HTTP/2 and sockets.
- Chunk extensions are skipped. The body is not unpacked (`Content-Encoding`).
- One parser is built. On x86-64 with GCC and Clang, upstream adds a second, faster one with SSE4.2.
- On Windows `llhttp.h` marks its functions as `dllexport`, so a program or a DLL that links this library exports them too.

## 📄 License

llhttp uses the MIT license and is linked statically here. The wrapper itself uses the MIT license (file `LICENSE`). The two C++17 headers installed with the package have their own licenses: tl::expected CC0, span-lite Boost Software License 1.0.

---

🤖 AI model used: Claude Opus 5.6 eXtra
