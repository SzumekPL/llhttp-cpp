#pragma once
// C++17/C++23 wrapper for llhttp 9.5.0, the HTTP/1.x parser of Node.js. Feed it bytes cut anywhere, get whole
// messages (Parser::read) or the head and the body as they come (Parser::next). No callbacks. Errors carry
// llhttp's HPE_* code as std::error_code (llhttp::errc) and the place in the stream.

#include <llhttp.h>

#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

namespace llhttp {

// Everything up to shared::State is shared by the C++17 and C++23 variants below: one category object,
// so error codes compare equal in a program that mixes both standards.

// The HPE_* codes a Parser can give: e.code == llhttp::errc::invalid_method. The last two are the wrapper's own.
enum class errc {
    strict = HPE_STRICT, // a line end or a chunk extension that is not exactly as it should be
    lf_expected = HPE_LF_EXPECTED,
    unexpected_content_length = HPE_UNEXPECTED_CONTENT_LENGTH, // a second Content-Length
    closed_connection = HPE_CLOSED_CONNECTION,                 // data after the last message, or a call after finish()
    invalid_method = HPE_INVALID_METHOD,
    invalid_url = HPE_INVALID_URL,
    invalid_constant = HPE_INVALID_CONSTANT, // no HTTP/ where it should be
    invalid_version = HPE_INVALID_VERSION,
    invalid_header_token = HPE_INVALID_HEADER_TOKEN,
    invalid_content_length = HPE_INVALID_CONTENT_LENGTH,
    invalid_chunk_size = HPE_INVALID_CHUNK_SIZE,
    invalid_status = HPE_INVALID_STATUS,
    invalid_eof_state = HPE_INVALID_EOF_STATE, // the stream ended inside a message
    invalid_transfer_encoding = HPE_INVALID_TRANSFER_ENCODING,
    paused_upgrade = HPE_PAUSED_UPGRADE,       // a call after a message with Message::upgrade
    paused_h2_upgrade = HPE_PAUSED_H2_UPGRADE, // the client speaks HTTP/2: the bytes were its connection preface
    cr_expected = HPE_CR_EXPECTED,
    unexpected_space = HPE_UNEXPECTED_SPACE, // before the first header
    head_too_large = 1000,                   // over Options::maxHead or maxHeaders; a server answers 431
    body_too_large = 1001,                   // over Options::maxBody; a server answers 413
};

} // namespace llhttp

template <>
struct std::is_error_code_enum<llhttp::errc> : std::true_type {};

namespace llhttp {

// name() "llhttp"; message() is the name of the code in C, "HPE_INVALID_METHOD". Error::message says more.
inline const std::error_category& category() noexcept
{
    struct Category : std::error_category {
        const char* name() const noexcept override { return "llhttp"; }
        std::string message(int c) const override
        {
            switch (c) { // not llhttp_errno_name(): it calls abort() for a code it does not know
#define LLHTTP_CPP_CASE(number, name, text) \
    case number: return "HPE_" #name;
                HTTP_ERRNO_MAP(LLHTTP_CPP_CASE)
#undef LLHTTP_CPP_CASE
            case static_cast<int>(errc::head_too_large): return "head too large";
            case static_cast<int>(errc::body_too_large): return "body too large";
            }
            return "unknown error";
        }
    };
    static const Category c;
    return c;
}

inline std::error_code make_error_code(errc e) noexcept { return {static_cast<int>(e), category()}; }

struct Error {
    std::error_code code; // compare: e.code == llhttp::errc::invalid_method
    std::string message;  // "byte 4: Invalid method encountered": llhttp's own text
    std::uint64_t offset; // where it stopped, in bytes from the start of the stream: at the bad byte or just after it
};

enum class Type {
    Both = HTTP_BOTH, // the first message decides, and all the others must be of the same type
    Request = HTTP_REQUEST,
    Response = HTTP_RESPONSE,
};

struct Header {
    std::string name;  // as sent: "Content-Type" or "content-type"
    std::string value; // without the spaces around it
};

struct Message {
    Type type = Type::Request; // never Both
    std::string method;        // "GET"; empty in a response
    std::string url;           // as sent: not decoded, not checked for "..". Empty in a response
    int status = 0;            // 0 in a request
    std::string reason;        // the text after the status, often empty
    std::string protocol;      // "HTTP"; llhttp also takes "RTSP" and "ICE"
    int versionMajor = 0;      // 1.1, 1.0, but also 2.0 and 0.9 ("GET /" without a version)
    int versionMinor = 0;
    std::vector<Header> headers; // in order, repeated ones too
    std::string body;            // without the chunked encoding; still compressed, if it was
    // Headers that came after a chunked body. Do not mix them with the headers: the sender could replace those.
    std::vector<Header> trailers;
    // Another message may follow. If not, close the connection: more data is errc::closed_connection.
    // Known when the message is complete.
    bool keepAlive = false;
    // What follows is another protocol: the client asks for one (CONNECT, or Upgrade as in WebSocket), or the server
    // has agreed. Its first bytes are what is left of the input. A server may say no: Parser::refuseUpgrade.
    // Known when the message is complete.
    bool upgrade = false;
    // A response without a length: the body ends with the connection, so only Parser::finish gives the message,
    // and nothing tells whether it was cut.
    bool needsEof = false;

    // The values of all headers with this name in any case, in order; empty if there is none. Valid as long as
    // the headers. Look at size(): two Host headers are a known attack, and llhttp lets them through.
    std::vector<std::string_view> values(std::string_view name) const
    {
        const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c; };
        const auto same = [&](std::string_view s) {
            std::size_t i = 0;
            while (i < s.size() && i < name.size() && lower(s[i]) == lower(name[i]))
                ++i;
            return i == s.size() && i == name.size();
        };
        std::vector<std::string_view> found;
        for (const Header& h : headers)
            if (same(h.name))
                found.push_back(h.value);
        return found;
    }
};

// Broken input that llhttp can be told to accept. Each one is dangerous: when a proxy in front reads the same bytes
// in another way, a client can hide a second request in the first ("request smuggling"). Leave them alone unless
// you know the peer that needs one.
struct Lenient {
    // Any byte but CR and LF in values, and after such a byte LF alone ends the line; values over several lines;
    // "Content-Length : 5"; a space before the first header; CR alone after an empty value.
    bool headers = false;
    bool headerValueRelaxed = false; // control characters in values, but no NUL, CR or LF: the mildest one
    bool chunkedLength = false;      // Content-Length together with Transfer-Encoding; chunked wins
    // Requests with chunked twice, or not as the last encoding: then the body has no end. All that follows belongs
    // to it, as it came, and only finish() gives the message.
    bool transferEncoding = false;
    bool version = false;           // any version of two digits, such as HTTP/9.9
    bool keepAlive = false;         // messages after "Connection: close" and HTTP/1.0
    bool dataAfterClose = false;    // other data there: it is dropped without a word
    bool optionalLfAfterCr = false; // CR alone ends a line, but not one with a header value
    // LF alone ends a line. After a request line or a chunk size that ends so, llhttp 9.5.0 wants a second LF
    // (or optionalLfAfterCr) and takes the empty line that ends a request without headers for it.
    bool optionalCrBeforeLf = false;
    bool optionalCrlfAfterChunk = false; // no line end after the data of a chunk
    bool spacesAfterChunkSize = false;   // "5  \r\n"
};

// llhttp itself has no limits: a peer could fill the memory with one endless header.
struct Options {
    // Bytes of the url, the reason, the names and values of headers and trailers, and the chunk extensions (which
    // are dropped), together in one message. Not counted: what llhttp skips, such as spaces before a value.
    std::size_t maxHead = 64 * 1024;
    std::size_t maxHeaders = 100;            // headers and trailers together
    std::size_t maxBody = 8 * 1024 * 1024;   // of a message from read() and finish(); next() does not collect the body
    Lenient lenient;
};

// What Parser::next found.
enum class Event {
    NeedInput, // nothing more in this input: call again with the next one
    Head,      // the start line and the headers are in message(); the body is still in the input
    Body,      // a piece of the body is in message().body, until the next call
    End,       // the message is complete: trailers, keepAlive and upgrade are known
};

namespace shared {

// The object C holds as user data. On the heap, so it stays put when the Parser moves.
struct State {
    State(Type type, const Options& o) : options(o)
    {
        llhttp_init(&c, static_cast<llhttp_type_t>(type), &settings());
        c.data = this;
        llhttp_set_lenient_headers(&c, o.lenient.headers);
        llhttp_set_lenient_header_value_relaxed(&c, o.lenient.headerValueRelaxed);
        llhttp_set_lenient_chunked_length(&c, o.lenient.chunkedLength);
        llhttp_set_lenient_transfer_encoding(&c, o.lenient.transferEncoding);
        llhttp_set_lenient_version(&c, o.lenient.version);
        llhttp_set_lenient_keep_alive(&c, o.lenient.keepAlive);
        llhttp_set_lenient_data_after_close(&c, o.lenient.dataAfterClose);
        llhttp_set_lenient_optional_lf_after_cr(&c, o.lenient.optionalLfAfterCr);
        llhttp_set_lenient_optional_cr_before_lf(&c, o.lenient.optionalCrBeforeLf);
        llhttp_set_lenient_optional_crlf_after_chunk(&c, o.lenient.optionalCrlfAfterChunk);
        llhttp_set_lenient_spaces_after_chunk_size(&c, o.lenient.spacesAfterChunkSize);
    }
    State(const State&) = delete;
    State& operator=(const State&) = delete;

    llhttp_t c;
    Options options;
    Message message;
    std::uint64_t offset = 0; // bytes read so far
    std::size_t headSize = 0; // counted against maxHead
    int skipBody = 0;         // what on_headers_complete returns for the next response, see Parser::responseTo
    bool inHeader = false, inTrailers = false;
    bool head = false, body = false, end = false; // events that next() has not given yet, in this order
    bool bodyGiven = false;                       // next() gave message.body: it goes before the next piece
    // Set: the stream is broken or over, and every call gives this error. C forgets it in llhttp_finish().
    std::error_code failed;
    const char* why = "";
    std::exception_ptr exception;

    void fail(std::error_code code, const char* reason) noexcept
    {
        failed = code;
        why = reason;
        head = body = end = false;
    }

    // Reads `size` bytes, or fewer when a message or its head is complete or the bytes are bad.
    // Afterwards look at the events, then at `failed`. Throws only std::bad_alloc and std::length_error.
    std::size_t run(const char* data, std::size_t size)
    {
        if (size == 0)
            data = ""; // never NULL: C would lose a header that has begun, then read from address 0
        llhttp_errno_t e = llhttp_execute(&c, data, size);
        const std::size_t read = e == HPE_OK ? size : static_cast<std::size_t>(llhttp_get_error_pos(&c) - data);
        offset += read;
        if (e == HPE_PAUSED) {
            llhttp_resume(&c);
            e = HPE_OK;
            if (end) // C still has to close the message: only now it tells about an upgrade
                e = llhttp_execute(&c, "", 0);
        }
        if (exception) {
            fail(std::make_error_code(std::errc::not_enough_memory), "no memory for the message");
            std::rethrow_exception(std::exchange(exception, nullptr));
        }
        if (e == HPE_PAUSED_UPGRADE) {
            message.upgrade = true;
            failed = make_error_code(errc::paused_upgrade); // the events stay
            why = "the connection was upgraded to another protocol";
        } else if (e != HPE_OK && !failed) { // if set: a limit
            failed = {e, category()};
            why = llhttp_get_error_reason(&c);
        }
        return read;
    }

    // C callbacks. No exception may cross the C frames: it is kept here and rethrown when C has returned.
    template <class F>
    static int call(llhttp_t* c, F f) noexcept
    {
        State& s = *static_cast<State*>(c->data);
        try {
            return f(s);
        } catch (...) {
            s.exception = std::current_exception();
            return -1;
        }
    }

    int count(std::size_t n)
    {
        if (n > options.maxHead - headSize) {
            fail(make_error_code(errc::head_too_large), "the start line and headers are over Options::maxHead");
            return -1;
        }
        headSize += n;
        return 0;
    }
    int add(std::string& to, const char* p, std::size_t n)
    {
        const int r = count(n);
        if (r == 0)
            to.append(p, n);
        return r;
    }

    std::vector<Header>& fields() { return inTrailers ? message.trailers : message.headers; }

    static const llhttp_settings_t& settings()
    {
        static const llhttp_settings_t all = [] {
            llhttp_settings_t on;
            llhttp_settings_init(&on);
            on.on_message_begin = [](llhttp_t* c) {
                return call(c, [](State& s) {
                    s.message = Message();
                    s.headSize = 0;
                    s.inHeader = s.inTrailers = false;
                    // With the lenient keepAlive C keeps the length of a body it skipped (HEAD, 304), and would read
                    // the digits of the next Content-Length as more digits of the old one.
                    s.c.content_length = 0;
                    return 0;
                });
            };
            on.on_protocol = [](llhttp_t* c, const char* p, std::size_t n) {
                return call(c, [=](State& s) { return s.add(s.message.protocol, p, n); });
            };
            on.on_url = [](llhttp_t* c, const char* p, std::size_t n) {
                return call(c, [=](State& s) { return s.add(s.message.url, p, n); });
            };
            on.on_status = [](llhttp_t* c, const char* p, std::size_t n) {
                return call(c, [=](State& s) { return s.add(s.message.reason, p, n); });
            };
            on.on_header_field = [](llhttp_t* c, const char* p, std::size_t n) {
                return call(c, [=](State& s) {
                    if (!s.inHeader) {
                        if (s.message.headers.size() + s.message.trailers.size() >= s.options.maxHeaders) {
                            s.fail(make_error_code(errc::head_too_large), "more headers than Options::maxHeaders");
                            return -1;
                        }
                        s.fields().emplace_back();
                        s.inHeader = true;
                    }
                    return s.add(s.fields().back().name, p, n);
                });
            };
            on.on_header_value = [](llhttp_t* c, const char* p, std::size_t n) {
                return call(c, [=](State& s) { return s.add(s.fields().back().value, p, n); });
            };
            on.on_header_value_complete = [](llhttp_t* c) {
                return call(c, [](State& s) {
                    // C leaves the spaces that follow a value, and with lenient headers a name ("Upgrade : x").
                    for (std::string* t : {&s.fields().back().name, &s.fields().back().value})
                        t->erase(t->find_last_not_of(" \t") + 1);
                    s.inHeader = false;
                    return 0;
                });
            };
            on.on_headers_complete = [](llhttp_t* c) { return call(c, [](State& s) { return s.headComplete(); }); };
            on.on_body = [](llhttp_t* c, const char* p, std::size_t n) {
                return call(c, [=](State& s) {
                    s.message.body.append(p, n);
                    s.body = s.body || n != 0;
                    return 0;
                });
            };
            on.on_chunk_extension_name = on.on_chunk_extension_value = [](llhttp_t* c, const char*, std::size_t n) {
                return call(c, [=](State& s) { return s.count(n); });
            };
            on.on_message_complete = [](llhttp_t* c) {
                return call(c, [](State& s) {
                    s.message.keepAlive = llhttp_should_keep_alive(&s.c) != 0;
                    s.end = true;
                    return static_cast<int>(HPE_PAUSED);
                });
            };
            return on;
        }();
        return all;
    }

    // A Transfer-Encoding whose last one is not chunked: only the end of the connection ends the body.
    bool endlessEncoding() const { return (c.flags & (F_TRANSFER_ENCODING | F_CHUNKED)) == F_TRANSFER_ENCODING; }

    int headComplete()
    {
        const bool response = c.type == HTTP_RESPONSE;
        // C has this check too, but skips it for a request with Upgrade and with the lenient chunkedLength.
        if (!response && endlessEncoding() && !options.lenient.transferEncoding) {
            fail(make_error_code(errc::invalid_transfer_encoding), "Request has invalid `Transfer-Encoding`");
            return -1;
        }
        message.type = response ? Type::Response : Type::Request;
        if (response)
            message.status = c.status_code;
        else
            message.method = llhttp_method_name(static_cast<llhttp_method_t>(c.method));
        if (message.protocol.empty()) // C does not name it for Type::Both and for "GET /" without a version
            message.protocol = "HTTP";
        message.versionMajor = c.http_major;
        message.versionMinor = c.http_minor;
        inTrailers = true; // the headers that come from now on
        head = true;
        int skip = 0;
        if (response && c.status_code >= 200)
            skip = std::exchange(skipBody, 0);
        else if (c.status_code / 100 == 1 && c.status_code != 101) {
            skip = 1; // the real response is still to come; C reads a body for 104 and up
            c.flags = F_CONNECTION_KEEP_ALIVE; // and after "Connection: close" or in HTTP/1.0 C would refuse it
        }
        if (skip == 2 && c.status_code >= 300) // the proxy refused the CONNECT: an ordinary response
            skip = 0;
        message.needsEof = skip == 0 && llhttp_message_needs_eof(&c) != 0;
        return skip != 0 ? skip : static_cast<int>(HPE_PAUSED);
    }
};

} // namespace shared
} // namespace llhttp

// C++23: std::expected and std::span. Older: the header-only tl::expected and span-lite (which
// itself uses std::span in C++20), fetched by CMake and installed next to this header.
// Each variant opens its own inline namespace, so a program mixing C++17 and C++23 targets gets
// distinct symbols instead of one inline function name with two different return types.
#if __has_include(<version>)
#include <version>
#endif
#if defined(__cpp_lib_expected) && __cpp_lib_expected >= 202202L
#include <expected>
#include <span>
namespace llhttp { inline namespace cxx23 {
using std::expected;
using std::span;
using std::unexpected;
#else
#include <nonstd/span.hpp>
#include <tl/expected.hpp>
namespace llhttp { inline namespace cxx17 {
using nonstd::span;
using tl::expected;
using tl::unexpected;
#endif

template <class T>
using Result = expected<T, Error>;

// The exception API for every function: throws std::system_error(code, message).
template <class T>
T orThrow(Result<T> r)
{
    if (!r) {
        const Error& e = r.error();
        if (e.message == e.code.message())
            throw std::system_error(e.code); // what() would repeat the same text twice
        throw std::system_error(e.code, e.message);
    }
    if constexpr (!std::is_void_v<T>)
        return std::move(*r);
}

// What every function reads: a std::string, std::string_view or literal (without the NUL at its end), a std::vector,
// std::array or span of std::uint8_t. Does not own the bytes: like a std::string_view, it is for parameters.
class Input : public span<const std::uint8_t> {
    using Span = span<const std::uint8_t>;

public:
    Input() = default;

    template <class T, std::enable_if_t<std::is_convertible_v<const T&, Span>, int> = 0>
    Input(const T& data) : Span(data)
    {
    }

    // Classes only. Not a char*: in f(p, n) the size n would be taken for the next parameter. Say
    // std::string_view(p, n).
    template <class T, std::enable_if_t<std::is_class_v<T> && !std::is_convertible_v<const T&, Span> &&
                                            std::is_convertible_v<const T&, std::string_view>, int> = 0>
    Input(const T& text)
        : Span(reinterpret_cast<const std::uint8_t*>(std::string_view(text).data()), std::string_view(text).size())
    {
    }

    // A literal or a constant array: all of it, but for one NUL at its end. A NUL inside is data.
    template <std::size_t N>
    Input(const char (&text)[N]) : Input(std::string_view(text, text[N - 1] == '\0' ? N - 1 : N))
    {
    }

    // A buffer, not text: say how much of it is data, std::string_view(buf, n).
    template <std::size_t N>
    Input(char (&)[N]) = delete;

    // {pointer, size} and {first, last}, as for a span.
    template <class It, std::enable_if_t<std::is_constructible_v<Span, It, std::size_t>, int> = 0>
    Input(It first, std::size_t size) : Span(first, size)
    {
    }
    template <class It, class End,
              std::enable_if_t<!std::is_integral_v<End> && std::is_constructible_v<Span, It, End>, int> = 0>
    Input(It first, End last) : Span(first, last)
    {
    }
};

// The parser of one direction of one connection; move-only. For a new connection make a new Parser.
// The first error is final: every later call gives it again. So does a moved-from object, with
// std::errc::invalid_argument. Like any std::string, a message can throw std::bad_alloc; that is final too.
class Parser {
public:
    explicit Parser(Type type, const Options& options = {}) : s_(std::make_unique<shared::State>(type, options)) {}

    // The next whole message, or nullopt when `in` holds no more of them. Takes what it read off the front of `in`
    // and keeps the beginning of a message itself, so give each piece of the stream once and call until nullopt:
    //     Input in = piece;
    //     while (std::optional<Message> m = orThrow(parser.read(in)))
    // Errors: any errc. The messages before the bad bytes come first.
    [[nodiscard]] Result<std::optional<Message>> read(Input& in)
    {
        for (;;) {
            const Result<Event> e = step(in);
            if (!e)
                return unexpected<Error>(e.error());
            if (*e == Event::NeedInput)
                return std::optional<Message>();
            if (*e == Event::End)
                return std::optional<Message>(std::move(s_->message));
            if (s_->message.body.size() > s_->options.maxBody)
                s_->fail(make_error_code(errc::body_too_large), "the body is over Options::maxBody");
        }
    }

    // The same step by step, for a body too large to keep or an answer before the body ("Expect: 100-continue").
    // Call until NeedInput, not until `in` is empty: a message can end without another byte.
    // After Head or Body, read() may take over: it gives the message with the rest of the body. The other way round,
    // what read() has of the body comes with the next Body or, if there is none, End.
    [[nodiscard]] Result<Event> next(Input& in)
    {
        const Result<Event> e = step(in);
        if (e && *e == Event::Body)
            s_->bodyGiven = true;
        return e;
    }

    // What next() has read of the current message.
    const Message& message() const noexcept
    {
        static const Message none;
        return s_ ? s_->message : none;
    }

    // Call when the connection is closed and all the input was read, or a cut message goes unnoticed.
    // Gives the message that only the end of the connection completes (Message::needsEof), or whose End next() has
    // not given yet; else nullopt.
    // Errors: invalid_eof_state (a message was cut). Every later call gives closed_connection.
    [[nodiscard]] Result<std::optional<Message>> finish()
    {
        Result<std::optional<Message>> last;
        if (!s_ || s_->failed != errc::paused_upgrade || s_->head || s_->body || s_->end) {
            Input none;
            last = read(none);
            if (!last)
                return last;
            if (!*last) {
                const llhttp_errno_t e = llhttp_finish(&s_->c);
                if (std::exchange(s_->end, false)) {
                    last = std::optional<Message>(std::move(s_->message));
                } else if (e != HPE_OK) {
                    s_->fail({e, category()}, "the stream ended inside a message");
                    return error();
                }
            }
        }
        s_->fail(make_error_code(errc::closed_connection), "finish() was called");
        return last;
    }

    // For a server after a message with `upgrade`: you answered it like any other request (405, 200) and go on
    // with HTTP. The request may have a body that llhttp did not read, such as that of a CONNECT; its bytes would pass
    // for the next request, so then the next call gives errc::unexpected_content_length: close the connection.
    void refuseUpgrade() noexcept
    {
        if (!s_ || s_->failed != errc::paused_upgrade)
            return;
        const llhttp_t& c = s_->c;
        if (s_->endlessEncoding() ||
            (c.method == HTTP_CONNECT && (c.content_length != 0 || (c.flags & F_CHUNKED) != 0))) {
            s_->failed = make_error_code(errc::unexpected_content_length);
            s_->why = "the refused request has a body, which was not read";
            return;
        }
        s_->failed.clear();
        llhttp_resume_after_upgrade(&s_->c);
    }

    // For a client: the method of the request that the next response answers. Needed for "HEAD" (the response has no
    // body, whatever its Content-Length says) and "CONNECT" (after a 2xx the tunnel begins: Message::upgrade).
    // Holds for one response, not counting the 1xx before it.
    void responseTo(std::string_view method) noexcept
    {
        if (s_)
            s_->skipBody = method == "HEAD" ? 1 : method == "CONNECT" ? 2 : 0;
    }

private:
    unexpected<Error> error() const
    {
        if (!s_)
            return unexpected<Error>(
                Error{std::make_error_code(std::errc::invalid_argument), "the parser was moved from", 0});
        return unexpected<Error>(
            Error{s_->failed, "byte " + std::to_string(s_->offset) + ": " + s_->why, s_->offset});
    }

    Result<Event> step(Input& in)
    {
        if (!s_)
            return error();
        shared::State& s = *s_;
        if (std::exchange(s.bodyGiven, false))
            s.message.body.clear();
        if (!s.head && !s.body && !s.end && !s.failed)
            in = in.subspan(s.run(reinterpret_cast<const char*>(in.data()), in.size()));
        if (std::exchange(s.head, false))
            return Event::Head;
        if (std::exchange(s.body, false))
            return Event::Body;
        if (std::exchange(s.end, false))
            return Event::End;
        if (s.failed)
            return error();
        return Event::NeedInput;
    }

    std::unique_ptr<shared::State> s_;
};

}} // namespace llhttp::cxx23 or llhttp::cxx17
