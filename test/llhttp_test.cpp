// Compares the wrapper with the raw C API on the same bytes: the same messages, the same error at the same byte,
// however the bytes are cut. Deliberate differences from C, each asserted below:
// - spaces after a value (and with lenient headers after a name) are removed: trimmed() in Raw, testMessage
// - an empty piece with a NULL pointer is harmless: testEmptyPieces
// - an error is final, also for finish(); C's llhttp_finish() then says HPE_OK: testAfterTheEnd
// - finish() right after a complete message is no error; C says HPE_INVALID_EOF_STATE while paused: testAfterTheEnd
// - a refused CONNECT with a body ends the stream; C reads the body as the next request: testUpgrade
// - a request where chunked is not the last encoding is an error also with Upgrade and with the lenient chunkedLength,
//   and before its head is given: testTransferEncoding
// - no 1xx response has a body; C reads one for 104 and up: testSkippedBody
// - the response after a 1xx is read also when the 1xx says "Connection: close" or is HTTP/1.0: testSkippedBody
// - with the lenient keepAlive the length of a skipped body does not spoil the next one: testSkippedBody
// - limits: testLimits
#undef NDEBUG
#include <llhttp.hpp>

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#ifdef _MSC_VER
#include <crtdbg.h>
#endif

using llhttp::errc;
using llhttp::Event;
using llhttp::Input;
using llhttp::Lenient;
using llhttp::Message;
using llhttp::Options;
using llhttp::orThrow;
using llhttp::Parser;
using llhttp::Type;
using namespace std::string_literals;
using namespace std::string_view_literals;

// ---- An allocation that fails on demand, for testNoMemory ----

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic ignored "-Wmismatched-new-delete" // it sees free() inlined, but not the malloc() below
#endif

static long failAfter = -1; // the allocation to fail, counted from 0; -1: none

void* operator new(std::size_t n)
{
    if (failAfter >= 0 && failAfter-- == 0)
        throw std::bad_alloc();
    if (void* p = std::malloc(n ? n : 1))
        return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

// ---- What one run over a stream gives ----

struct Outcome {
    std::vector<std::string> messages; // the complete ones
    std::string partial;               // the head and body of one that never ended
    std::string last;                  // "eof", "upgrade @30" or "error 6 @4: Invalid method encountered"

    bool operator==(const Outcome& o) const
    {
        return messages == o.messages && partial == o.partial && last == o.last;
    }
};

std::string text(const std::vector<llhttp::Header>& headers)
{
    std::string s;
    for (const auto& h : headers)
        s += "[" + h.name + "=" + h.value + "]";
    return s;
}

std::string head(const Message& m)
{
    return (m.type == Type::Request ? "request " : "response ") + m.method + " " + m.url + " " + m.protocol + "/" +
           std::to_string(m.versionMajor) + "." + std::to_string(m.versionMinor) + " " + std::to_string(m.status) + " " +
           m.reason + " " + text(m.headers) + (m.needsEof ? " until eof" : "");
}

std::string whole(const Message& m)
{
    return head(m) + " {" + m.body + "} " + text(m.trailers) + (m.keepAlive ? " keep-alive" : " close");
}

std::string error(int code, std::uint64_t offset, std::string_view reason)
{
    return "error " + std::to_string(code) + " @" + std::to_string(offset) + ": " + std::string(reason);
}

using Pieces = std::vector<std::string_view>;

// A copy of a piece in memory of exactly its size, gone after the call: a pointer kept too long is caught by ASan.
struct Copy {
    explicit Copy(std::string_view s) : data(new char[s.size()]), size(s.size())
    {
        if (size)
            std::memcpy(data.get(), s.data(), size);
    }
    Input input() const { return std::string_view(data.get(), size); }
    std::unique_ptr<char[]> data;
    std::size_t size;
};

// ---- The raw C API, with the gluing that every user of it writes ----

constexpr struct {
    void (*set)(llhttp_t*, int);
    bool Lenient::* option;
} lenientFlags[] = {
    {llhttp_set_lenient_headers, &Lenient::headers},
    {llhttp_set_lenient_header_value_relaxed, &Lenient::headerValueRelaxed},
    {llhttp_set_lenient_chunked_length, &Lenient::chunkedLength},
    {llhttp_set_lenient_transfer_encoding, &Lenient::transferEncoding},
    {llhttp_set_lenient_version, &Lenient::version},
    {llhttp_set_lenient_keep_alive, &Lenient::keepAlive},
    {llhttp_set_lenient_data_after_close, &Lenient::dataAfterClose},
    {llhttp_set_lenient_optional_lf_after_cr, &Lenient::optionalLfAfterCr},
    {llhttp_set_lenient_optional_cr_before_lf, &Lenient::optionalCrBeforeLf},
    {llhttp_set_lenient_optional_crlf_after_chunk, &Lenient::optionalCrlfAfterChunk},
    {llhttp_set_lenient_spaces_after_chunk_size, &Lenient::spacesAfterChunkSize},
};
constexpr unsigned flagCount = sizeof lenientFlags / sizeof *lenientFlags;
constexpr unsigned allFlags = (1u << flagCount) - 1;
constexpr unsigned chunkedLength = 1u << 2, transferEncoding = 1u << 3, keepAlive = 1u << 5;
static_assert(lenientFlags[2].option == &Lenient::chunkedLength && lenientFlags[3].option == &Lenient::transferEncoding &&
              lenientFlags[5].option == &Lenient::keepAlive);

struct Run {
    Type type = Type::Request;
    unsigned flags = 0;            // bit i: lenientFlags[i]
    std::string_view method = {};  // for responseTo, before each message
    bool refuseUpgrades = false;   // go on with HTTP after an upgrade
};

std::string trimmed(std::string s) { return s.erase(s.find_last_not_of(" \t") + 1); }

struct Raw {
    llhttp_t c;
    llhttp_settings_t settings;
    Run run;
    Message m; // only as a place for the values
    std::string name, value;
    bool headDone = false;
    Outcome out;
    bool strict = true; // with the deliberate differences that callbacks can make; false: C as it is
    bool unread = false;

    static Raw& self(llhttp_t* p) { return *static_cast<Raw*>(p->data); }

    explicit Raw(const Run& r) : run(r)
    {
        llhttp_settings_init(&settings);
        settings.on_message_begin = [](llhttp_t* p) {
            self(p).m = Message();
            self(p).headDone = false;
            if (self(p).strict)
                p->content_length = 0;
            return 0;
        };
        settings.on_protocol = [](llhttp_t* p, const char* at, std::size_t n) {
            self(p).m.protocol.append(at, n);
            return 0;
        };
        settings.on_url = [](llhttp_t* p, const char* at, std::size_t n) {
            self(p).m.url.append(at, n);
            return 0;
        };
        settings.on_status = [](llhttp_t* p, const char* at, std::size_t n) {
            self(p).m.reason.append(at, n);
            return 0;
        };
        settings.on_header_field = [](llhttp_t* p, const char* at, std::size_t n) {
            self(p).name.append(at, n);
            return 0;
        };
        settings.on_header_value = [](llhttp_t* p, const char* at, std::size_t n) {
            self(p).value.append(at, n);
            return 0;
        };
        settings.on_header_value_complete = [](llhttp_t* p) {
            Raw& s = self(p);
            (s.headDone ? s.m.trailers : s.m.headers).push_back({trimmed(s.name), trimmed(s.value)});
            s.name.clear();
            s.value.clear();
            return 0;
        };
        settings.on_headers_complete = [](llhttp_t* p) {
            Raw& s = self(p);
            s.headDone = true;
            s.m.type = llhttp_get_type(p) == HTTP_REQUEST ? Type::Request : Type::Response;
            if (s.m.type == Type::Request)
                s.m.method = llhttp_method_name(static_cast<llhttp_method_t>(llhttp_get_method(p)));
            else
                s.m.status = llhttp_get_status_code(p);
            s.unread = (p->flags & (F_TRANSFER_ENCODING | F_CHUNKED)) == F_TRANSFER_ENCODING;
            if (s.strict && s.m.type == Type::Request && s.unread && !(s.run.flags & transferEncoding))
                return -1;
            s.m.versionMajor = llhttp_get_http_major(p);
            s.m.versionMinor = llhttp_get_http_minor(p);
            if (s.m.protocol.empty())
                s.m.protocol = "HTTP";
            const bool final = s.m.type == Type::Response && s.m.status >= 200;
            if (final && s.run.method == "HEAD")
                return 1;
            if (final && s.run.method == "CONNECT" && s.m.status < 300)
                return 2;
            s.m.needsEof = llhttp_message_needs_eof(p) != 0;
            if (!s.strict || s.m.status / 100 != 1 || s.m.status == 101)
                return 0;
            p->flags = F_CONNECTION_KEEP_ALIVE;
            return 1;
        };
        settings.on_body = [](llhttp_t* p, const char* at, std::size_t n) {
            self(p).m.body.append(at, n);
            return 0;
        };
        settings.on_message_complete = [](llhttp_t* p) {
            Raw& s = self(p);
            s.m.keepAlive = llhttp_should_keep_alive(p) != 0;
            s.out.messages.push_back(whole(s.m));
            s.headDone = false;
            return 0;
        };
        llhttp_init(&c, static_cast<llhttp_type_t>(run.type), &settings);
        c.data = this;
        for (unsigned i = 0; i < flagCount; ++i)
            lenientFlags[i].set(&c, (run.flags >> i) & 1);
    }
    Raw(const Raw&) = delete;
    Raw& operator=(const Raw&) = delete;

    Outcome parse(const Pieces& pieces)
    {
        std::uint64_t offset = 0;
        for (const std::string_view piece : pieces) {
            const Copy copy(piece);
            const char* p = copy.data.get(); // new char[0] is not NULL
            const char* const end = p + copy.size;
            llhttp_errno_t e;
            while ((e = llhttp_execute(&c, p, static_cast<std::size_t>(end - p))) != HPE_OK) {
                offset += static_cast<std::uint64_t>(llhttp_get_error_pos(&c) - p);
                p = llhttp_get_error_pos(&c);
                if (e == HPE_PAUSED_UPGRADE && run.refuseUpgrades &&
                    !((c.flags & F_TRANSFER_ENCODING) && !(c.flags & F_CHUNKED)) &&
                    !(c.method == HTTP_CONNECT && (c.content_length || (c.flags & F_TRANSFER_ENCODING)))) {
                    llhttp_resume_after_upgrade(&c);
                    continue;
                }
                if (e == HPE_CB_HEADERS_COMPLETE || (e == HPE_INVALID_TRANSFER_ENCODING && unread && headDone)) {
                    headDone = false; // the wrapper does not give this head
                    return finished(error(HPE_INVALID_TRANSFER_ENCODING, offset, "Request has invalid `Transfer-Encoding`"));
                }
                return finished(e == HPE_PAUSED_UPGRADE ? "upgrade @" + std::to_string(offset)
                                                        : error(e, offset, llhttp_get_error_reason(&c)));
            }
            offset += static_cast<std::uint64_t>(end - p);
        }
        const llhttp_errno_t e = llhttp_finish(&c);
        return finished(e == HPE_OK ? "eof" : error(e, offset, "the stream ended inside a message"));
    }

    Outcome finished(std::string last)
    {
        if (headDone)
            out.partial = head(m) + " {" + m.body + "}";
        out.last = std::move(last);
        return std::move(out);
    }
};

// ---- The wrapper, step by step (events) or by whole messages ----

Outcome wrapped(const Run& run, const Pieces& pieces, bool events)
{
    Options options;
    for (unsigned i = 0; i < flagCount; ++i)
        options.lenient.*lenientFlags[i].option = (run.flags >> i) & 1;
    Parser parser(run.type, options);
    parser.responseTo(run.method);

    Outcome out;
    std::string body;
    bool inside = false;
    std::uint64_t offset = 0;
    const auto complete = [&](Message m) {
        if (events)
            m.body = std::exchange(body, {});
        inside = false;
        out.messages.push_back(whole(m));
        parser.responseTo(run.method);
        if (m.upgrade && run.refuseUpgrades)
            parser.refuseUpgrade();
        return m.upgrade;
    };
    const auto failed = [&](const llhttp::Error& e) {
        const std::string prefix = "byte " + std::to_string(e.offset) + ": ";
        assert(e.message.compare(0, prefix.size(), prefix) == 0);
        if (inside)
            out.partial = head(parser.message()) + " {" + body + "}";
        // A refused request with an unread body: Raw stops there too.
        const bool unread = run.refuseUpgrades && e.message.find("the refused request") != std::string::npos;
        out.last = e.code == errc::paused_upgrade || unread
                       ? "upgrade @" + std::to_string(e.offset)
                       : error(e.code.value(), e.offset, std::string_view(e.message).substr(prefix.size()));
        // The first error is final.
        Input more = "GET / HTTP/1.1\r\n\r\n";
        const auto again = parser.next(more);
        assert(!again && again.error().code == e.code && again.error().offset == e.offset &&
               again.error().message == e.message && more.size() == 18);
        return out;
    };

    for (const std::string_view piece : pieces) {
        const Copy copy(piece);
        Input in = copy.input();
        for (bool more = true; more;) {
            const std::size_t before = in.size();
            if (events) {
                const auto e = parser.next(in);
                offset += before - in.size();
                if (!e)
                    return failed(e.error());
                switch (*e) {
                case Event::NeedInput: more = false; break;
                case Event::Head:
                    assert(!inside && parser.message().body.empty());
                    inside = true;
                    break;
                case Event::Body:
                    assert(inside && !parser.message().body.empty() && parser.message().body.size() <= piece.size());
                    body += parser.message().body;
                    break;
                case Event::End:
                    assert(inside);
                    complete(parser.message());
                }
            } else {
                auto m = parser.read(in);
                offset += before - in.size();
                if (!m)
                    return failed(m.error());
                if (*m)
                    complete(std::move(**m));
                else
                    more = false;
            }
        }
        assert(in.empty()); // nothing is left behind without a word
    }
    auto m = parser.finish();
    if (!m)
        return failed(m.error());
    if (*m)
        complete(std::move(**m));
    out.last = "eof";
    assert(offset == [&] {
        std::uint64_t n = 0;
        for (const auto p : pieces)
            n += p.size();
        return n;
    }());
    const auto again = parser.finish();
    assert(!again && again.error().code == errc::closed_connection);
    return out;
}

void print(const char* who, const Outcome& o)
{
    std::fprintf(stderr, "%s:\n", who);
    for (const auto& m : o.messages)
        std::fprintf(stderr, "  %s\n", m.c_str());
    std::fprintf(stderr, "  partial: %s\n  last: %s\n", o.partial.c_str(), o.last.c_str());
}

// An upgrade at the very end of the stream: C says it at once, read() and next() with the next call, and finish()
// takes it for a good end. So the last piece is followed by an empty one, for both.
std::vector<int> codesSeen; // the errors of C that some input has given

Outcome compare(const Run& run, Pieces pieces)
{
    pieces.push_back({});
    const Outcome raw = Raw(run).parse(pieces);
    const Outcome events = wrapped(run, pieces, true);
    Outcome messages = wrapped(run, pieces, false);
    messages.partial = raw.partial; // read() does not show it
    if (!(events == raw) || !(messages == raw)) {
        std::fprintf(stderr, "\nflags %x, type %d, in %d pieces:", run.flags, static_cast<int>(run.type),
                     static_cast<int>(pieces.size()));
        for (const auto p : pieces)
            std::fprintf(stderr, "\n---\n%.*s", static_cast<int>(p.size()), p.data());
        std::fprintf(stderr, "\n---\n");
        print("raw", raw);
        print("next()", events);
        print("read()", messages);
        std::abort();
    }
    if (raw.last.compare(0, 6, "error ") == 0)
        codesSeen.push_back(std::atoi(raw.last.c_str() + 6));
    return raw;
}

Pieces bytewise(std::string_view s, bool withEmpty = false)
{
    Pieces p;
    for (std::size_t i = 0; i < s.size(); ++i) {
        p.push_back(s.substr(i, 1));
        if (withEmpty)
            p.push_back(s.substr(i, 0));
    }
    return p;
}

// ---- The inputs: many come from test/request and test/response of llhttp ----

const std::string_view requests[] = {
    "",
    "\r\n\r\n",
    "GET / HTTP/1.1\r\n\r\n",
    "\r\n\r\nGET / HTTP/1.1\r\nHost: a\r\n\r\n",
    "GET /favicon.ico?a=1#x HTTP/1.1\r\nHost: 0.0.0.0=5000\r\nAccept: a,b;q=0.8\r\nEmpty:\r\nSpaces: \t \r\n"
    "Tail: x \t \r\n\r\n",
    "PUT /1 HTTP/1.1\r\nConnection: keep-alive\r\n\r\nPUT /2 HTTP/1.1\r\n\r\nPUT /3 HTTP/1.1\r\n\r\n",
    "PUT /url HTTP/1.0\r\n\r\nPUT /url HTTP/1.1\r\n\r\n",
    "PUT /url HTTP/1.0\r\nConnection: keep-alive\r\n\r\nPUT /url HTTP/1.1\r\n\r\n",
    "POST / HTTP/1.1\r\nContent-Length: 4\r\n\r\nq=42\r\n\r\nGET / HTTP/1.1\r\n\r\n",
    "POST / HTTP/1.1\r\nContent-Length: 4\r\nConnection: close\r\n\r\nq=42\r\n\r\nGET / HTTP/1.1\r\n\r\n",
    "POST / HTTP/1.1\r\nContent-Length: 4\r\nConnection: close foo\r\n\r\nq=42\r\n\r\nGET / HTTP/1.1\r\n\r\n",
    "PUT /url HTTP/1.1\r\nConnection: close, token, upgrade, token, keep-alive\r\n\r\n",
    "PUT /url HTTP/1.1\r\nConnection: keep\ralive\r\n\r\n",
    "GET /demo HTTP/1.1\r\nConnection: Something,\r\n Upgrade, ,Keep-Alive\r\nUpgrade: WebSocket\r\n\r\nHot diggity",
    // upgrades
    "GET /demo HTTP/1.1\r\nConnection: keep-alive, upgrade\r\nUpgrade: WebSocket\r\n\r\n\x81\x05hello",
    "GET /demo HTTP/1.1\r\nConnection: Upgrade\r\nUpgrade: h2c\r\n\r\nGET /next HTTP/1.1\r\n\r\n",
    "PUT /url HTTP/1.1\r\nConnection: upgrade\r\nContent-Length: 4\r\nUpgrade: ws\r\n\r\nabcdefgh",
    "PUT /url HTTP/1.1\r\nConnection: upgrade\r\nTransfer-Encoding: chunked\r\nUpgrade: ws\r\n\r\n2\r\nab\r\n0\r\n\r\nrest",
    "PUT /url HTTP/1.1\r\nConnection : upgrade\r\nContent-Length: 4\r\nUpgrade: ws\r\n\r\nabcdefgh",
    "CONNECT 0-home0.netscape.com:443 HTTP/1.0\r\nUser-agent: Mozilla/1.1N\r\n\r\nsome data\r\nand more",
    "PUT /url HTTP/1.1\r\nConnection: upgrade\r\nUpgrade: ws\r\nTransfer-Encoding: x\r\n\r\nGET / HTTP/1.1\r\n\r\n",
    "PUT /url HTTP/1.1\r\nConnection: upgrade\r\nUpgrade: ws\r\nTransfer-Encoding: chunked, x\r\n\r\n0\r\n\r\n",
    "CONNECT a:443 HTTP/1.1\r\nTransfer-Encoding: x\r\n\r\nGET / HTTP/1.1\r\n\r\n",
    "CONNECT a:443 HTTP/1.1\r\n\r\nGET / HTTP/1.1\r\n\r\n",
    "CONNECT a:443 HTTP/1.1\r\nContent-Length: 23\r\n\r\nGET /evil HTTP/1.1\r\n\r\n",
    "CONNECT a:443 HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n",
    "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\nframes",
    "PRI * HTTP/1.1\r\n\r\nSM\r\n\r\n",
    "PRI * HTTP/2.0\r\n\r\nXX\r\n\r\n",
    // Content-Length
    "PUT /url HTTP/1.1\r\nContent-Length: 003\r\nOhai: world\r\n\r\nabc",
    "PUT /url HTTP/1.1\r\nContent-Length: 18446744073709551615\r\n\r\nabc",
    "PUT /url HTTP/1.1\r\nContent-Length: 18446744073709551616\r\n\r\nabc",
    "PUT /url HTTP/1.1\r\nContent-Length: 1000000000000000000000\r\n\r\nabc",
    "PUT /url HTTP/1.1\r\nContent-Length: 1\r\nContent-Length: 2\r\n\r\nabc",
    "PUT /url HTTP/1.1\r\nContent-Length: 1\r\nContent-Length: 1\r\n\r\nabc",
    "PUT /url HTTP/1.1\r\nContent-Length: 1, 1\r\n\r\nabc",
    "PUT /url HTTP/1.1\r\nContent-Length: +1\r\n\r\nabc",
    "PUT /url HTTP/1.1\r\nContent-Length: -1\r\n\r\nabc",
    "PUT /url HTTP/1.1\r\nContent-Length: 0x1\r\n\r\nabc",
    "PUT /url HTTP/1.1\r\nContent-Length: 4 2\r\n\r\nabc",
    "PUT /url HTTP/1.1\r\nContent-Length: \t3 \t\r\n\r\nabc",
    "PUT /url HTTP/1.1\r\nContent-Length:\r\n\r\nabc",
    "PUT /url HTTP/1.1\r\nContent-Length: 1\r\n 2\r\n\r\nabcdefghijklm",
    "PUT /url HTTP/1.1\r\nContent-Length : 3\r\n\r\nabc",
    "PUT /url HTTP/1.1\r\nContent-Length\t: 3\r\n\r\nabc",
    "PUT /url HTTP/1.1\r\nContent\rLength: 003\r\n\r\nabc",
    "PUT /url HTTP/1.1\r\nContent-Length: 3\r\n\rabc",
    "PUT /url HTTP/1.1\r\nContent-Length: 3\r\n\nabc",
    // Transfer-Encoding
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\na\r\n0123456789\r\n0\r\n\r\nGET / HTTP/1.1\r\n\r\n",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding:\tCHUNKED\t\r\n\r\nA\r\n0123456789\r\n000\r\n\r\n",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n6\r\n world\r\n0\r\nVary: *\r\n"
    "Content-Type: text/plain \r\n\r\nGET / HTTP/1.1\r\n\r\n",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n0\r\nContent-Length: 5\r\n\r\nhello",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n0\r\nTransfer-Encoding: x\r\n\r\nhello",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n0\r\nConnection: close\r\n\r\nGET / HTTP/1.1\r\n\r\n",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n5;ilovew3;a=b;c=\"I \\\"love\\\" ; it\";d\r\nhello\r\n0;x\r\n\r\n",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n2 erf\r\naa\r\n0 rrrr\r\n\r\n",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n2;\r\naa\r\n0\r\n\r\n",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n2; a\r\naa\r\n0\r\n\r\n",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n2;a=\"b\nGET / HTTP/1.1\r\n\r\n",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n2;a\nGET / HTTP/1.1\r\n\r\n",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n2 \r\naa\r\n0\r\n\r\n",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n0x2\r\naa\r\n0\r\n\r\n",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n-2\r\naa\r\n0\r\n\r\n",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n\r\naa\r\n0\r\n\r\n",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\nffffffffffffffff\r\naa",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n10000000000000000\r\naa",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nABCDE0\r\n\r\n",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nABCDEFG\r\n0\r\n\r\n",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nABCDE\r0\r\n\r\n",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nABCDE\n0\r\n\r\n",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n5\nABCDE\r\n0\r\n\r\n",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n5\rABCDE\r\n0\r\n\r\n",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n5\r\r;ABCD\r\n34\r\nE\r\n0\r\n\r\nGET / HTTP/1.1\r\n\r\n",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: pigeons\r\n\r\nabc",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: identity\r\nContent-Length: 3\r\n\r\nabc",
    "PUT /url HTTP/1.1\r\nContent-Length: 3\r\nTransfer-Encoding: identity\r\n\r\nabc",
    "PUT /url HTTP/1.1\r\nContent-Length: 3\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\nGET / HTTP/1.1\r\n\r\n",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: chunked\r\nContent-Length: 3\r\n\r\n0\r\n\r\nGET / HTTP/1.1\r\n\r\n",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: chunked, deflate\r\n\r\nWorld",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: chunked\t, deflate\r\n\r\nWorld",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: chunked\r\nTransfer-Encoding: deflate\r\n\r\nWorld",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: chunked\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: deflate\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nWorld\r\n0\r\n\r\n",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: deflate, chunked\r\n\r\n5\r\nWorld\r\n0\r\n\r\n",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: chunkedchunked\r\n\r\n5\r\nWorld\r\n0\r\n\r\n",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: \x0b"
    "chunked\r\n\r\n0\r\n\r\n",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding : chunked\r\n\r\n0\r\n\r\n",
    "PUT /url HTTP/1.1\r\nTransfer-Encoding: chunked\r\n  abc\r\n\r\n5\r\nWorld\r\n0\r\n\r\n",
    "POST /first HTTP/1.1\r\nTransfer-Encoding:\r\nContent-Length: 5\r\n\r\nhello",
    "PUT /url HTTP/1.0\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n0\r\n\r\n",
    // lines and headers
    "GET / HTTP/1.1\r\nFoo: 1\rBar: 2\r\n\r\n",
    "GET / HTTP/1.1\r\nHost: a\r\nx:x\nTransfer-Encoding: chunked\r\n\r\n1\r\nA\r\n0\r\n\r\n",
    "GET / HTTP/1.1\r\nHost: a\r\nx:\nTransfer-Encoding: chunked\r\n\r\n1\r\nA\r\n0\r\n\r\n",
    "GET / HTTP/1.1\r\nHost: a\r\nx:\rTransfer-Encoding: chunked\r\n\r\n1\r\nA\r\n0\r\n\r\n",
    "GET / HTTP/1.1\r\nConnection: close\r\nHost: a\r\n\rZGET /evil: HTTP/1.1\r\nHost: a\r\n\r\n",
    "GET / HTTP/1.1\r\nHost: a\r\n\nGET /evil HTTP/1.1\r\n\r\n",
    "GET / HTTP/1.1\nHost: a\n\n",
    "GET / HTTP/1.1\rHost: a\r\r",
    "GET / HTTP/1.1\r\nFo@: Failure\r\n\r\n",
    "GET / HTTP/1.1\r\n: Bar\r\n\r\n",
    "GET / HTTP/1.1\r\nname\r\n : value\r\n\r\n",
    "GET / HTTP/1.1\r\n Host: a\r\n\r\n",
    "GET / HTTP/1.1\r\n\tHost: a\r\n\r\n",
    "GET / HTTP/1.1\r\nHost: a\r\n b\r\n\r\n",
    "GET / HTTP/1.1\r\nX: a\x01"
    "b\r\nY: c\r\n\r\n",
    "GET / HTTP/1.1\r\nX: a\x01"
    "b\nY: c\r\n\r\n",
    "GET / HTTP/1.1\r\nX: a\0b\r\nY: c\r\n\r\n"sv,
    "GET / HTTP/1.1\r\nX\0: a\r\n\r\n"sv,
    "GET / HTTP/1.1\r\nX: \x80\xff\r\n\r\n",
    // the request line
    "GET /\r\n\r\n",
    "GET /\n\n",
    "GET  /  HTTP/1.1\r\n\r\n",
    "GET\t/ HTTP/1.1\r\n\r\n",
    "GET / \r\n\r\n",
    "GET / HTTP/1.1 \r\n\r\n",
    "GET / HTTP/9.9\r\n\r\n",
    "GET / HTTP/2.0\r\n\r\n",
    "GET / HTTP/1.10\r\n\r\n",
    "GET / HTTP/11.1\r\n\r\n",
    "GET / http/1.1\r\n\r\n",
    "GET / IHTTP/1.0\r\n\r\n",
    "GET / RTSP/1.0\r\n\r\n",
    "SETUP rtsp://a/b RTSP/1.0\r\nCSeq: 1\r\n\r\n",
    "ANNOUNCE /a HTTP/1.0\r\n\r\n",
    "SOURCE /music ICE/1.0\r\nHost: a\r\n\r\n",
    "GET /music ICE/1.0\r\nHost: a\r\n\r\n",
    "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\n\r\n",
    "QUERY / HTTP/1.1\r\n\r\n",
    "MKCOLA / HTTP/1.1\r\n\r\n",
    "get / HTTP/1.1\r\n\r\n",
    "GET /\x01 HTTP/1.1\r\n\r\n",
    "GET /\x80 HTTP/1.1\r\n\r\n",
    "GET /a\tb HTTP/1.1\r\n\r\n",
    "GET http://user@host@evil/ HTTP/1.1\r\n\r\n",
    "GET http://user@host:80/a?b?c#d#e HTTP/1.1\r\n\r\n",
    "GET ../a HTTP/1.1\r\n\r\n",
    "GET /../../etc/passwd HTTP/1.1\r\nHost: a\r\nHost: b\r\n\r\n",
    "\x16\x03\x01\x02", // TLS
    "HTTP/1.1 200 OK\r\n\r\n",
};

const std::string_view responses[] = {
    "HTTP/1.1 200 OK\r\nContent-Length: 11\r\nProxy-Connection: close\r\n\r\nhello world",
    "HTTP/1.1 200 OK\r\n\r\nuntil the end",
    "HTTP/1.1 200 OK\r\n\r\n",
    "HTTP/1.0 200 OK\r\nConnection: keep-alive\r\n\r\nHTTP/1.0 200 OK\r\n\r\n",
    "HTTP/1.1 204 No content\r\nConnection: close\r\n\r\nHTTP/1.1 200 OK\r\n\r\n",
    "HTTP/1.1 204 No content\r\n\r\nHTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n",
    "HTTP/1.1 304 Not Modified\r\nContent-Length: 10\r\n\r\nHTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello",
    "HTTP/1.1 304 Not Modified\r\nContent-Length: 1\r\nConnection: close\r\n\r\n"
    "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nabHTTP/1.1 204 x\r\n\r\n",
    "HTTP/1.1 304 Not Modified\r\nTransfer-Encoding: chunked\r\n\r\nHTTP/1.1 200 OK\r\n\r\n",
    "HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 404 Not Found\r\nContent-Length: 14\r\n\r\n404: Not Found",
    "HTTP/1.1 100 Continue\r\nContent-Length: 3\r\n\r\nHTTP/1.1 200 OK\r\nContent-Length: 1\r\n\r\nx",
    "HTTP/1.0 100 Continue\r\nConnection: close\r\n\r\nHTTP/1.1 200 OK\r\nContent-Length: 1\r\n\r\nx",
    "HTTP/1.1 103 Early Hints\r\nLink: </a.css>\r\n\r\nHTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nab",
    "HTTP/1.1 199 x\r\nContent-Length: 3\r\n\r\nabcHTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n",
    "HTTP/1.1 101 Switching Protocols\r\nConnection: upgrade\r\nUpgrade: h2c\r\nContent-Length: 4\r\n\r\nbodyproto",
    "HTTP/1.1 104 x\r\nTransfer-Encoding: gzip\r\n\r\nHTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n",
    "HTTP/1.1 101 Switching Protocols\r\n\r\nproto",
    "HTTP/1.1 200 OK\r\nConnection: upgrade\r\nUpgrade: h2c\r\nContent-Length: 4\r\n\r\nbody",
    "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nbo\r\n2;a=b\r\ndy\r\n0\r\nX: y\r\n\r\nHTTP/1.1 204 a\r\n\r\n",
    "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\nTransfer-Encoding: x\r\n\r\nHTTP/1.1 204 a\r\n\r\n",
    "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked, deflate\r\n\r\nWorld",
    "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nTransfer-Encoding: identity\r\n\r\nWorld",
    "HTTP/1.1 200 OK\r\nTransfer-Encoding: identity\r\n\r\nWorld",
    "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Length: 1\r\n\r\n0\r\n\r\n",
    "HTTP/1.1 200 OK\r\nContent-Length: 1\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n",
    "HTTP/1.1 200 OK\r\nContent-Length: 1\r\nContent-Length: 2\r\n\r\nab",
    "HTTP/1.1 205 Reset\r\nContent-Length: 1\r\n\r\nx",
    "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nConnection: close\r\n\r\n2ad731e3-4dcd-4f70-b871-0ad284b29ffc",
    "HTTP/1.1 200 OK\r\nContent-Length: 123\r\n\r\nHTTP/1.1 200 OK\r\nContent-Length: 456\r\n\r\n",
    "HTTP/1.1 407 Auth\r\nContent-Length: 2\r\n\r\nno",
    "HTTP/1.1 200\r\nContent-Length: 0\r\n\r\n",
    "HTTP/1.1 200 \r\nContent-Length: 0\r\n\r\n",
    "HTTP/1.1 500 Ori\xc3\xabntatieprobleem\r\nContent-Length: 0\r\n\r\n",
    "HTTP/1.1  200 OK\r\n\r\n",
    "HTTP/1.1 2 OK\r\n\r\n",
    "HTTP/1.1 2000 OK\r\n\r\n",
    "HTTP/1.1 000 OK\r\nContent-Length: 0\r\n\r\n",
    "HTTP/1.1 999 OK\r\nContent-Length: 0\r\n\r\n",
    "HTTP/1.1\t200 OK\r\n\r\n",
    "HTTP/01.1 200 OK\r\n\r\n",
    "HTTP/5.6 200 OK\r\n\r\n",
    "HTTP/0.9 200 OK\r\n\r\n",
    "HTP/1.1 200 OK\r\n\r\n",
    "HTTPER/1.1 200 OK\r\n\r\n",
    "RTSP/1.0 200 OK\r\nCSeq: 1\r\nContent-Length: 0\r\n\r\n",
    "ICE/1.0 200 OK\r\n\r\n",
    "HTTP/1.1 200 OK\nContent-Length: 0\n\n",
    "HTTP/1.1 200 OK\rContent-Length: 0\r\n\r\n",
    "HTTP/1.1 200 OK\r\rContent-Length: 4\r\n\r\nEvil",
    "HTTP/1.1 200 OK\r\n Host: foo\r\n\r\n",
    "GET / HTTP/1.1\r\n\r\n",
};

void testAgainstC()
{
    const auto test = [](Type type, std::string_view s) {
        for (const Type t : {type, Type::Both})
            for (const std::string_view method : {""sv, "HEAD"sv, "CONNECT"sv})
                for (const bool refuse : {false, true})
                    for (unsigned i = 0; i <= flagCount + 1; ++i) { // none, each alone, all
                        const Run run = {t, i == 0 ? 0 : i > flagCount ? allFlags : 1u << (i - 1), method, refuse};
                        const Outcome one = compare(run, {s});
                        if (t == Type::Both && i != 0)
                            continue; // enough
                        const Outcome bytes = compare(run, bytewise(s, true));
                        assert(bytes == one); // cutting changes nothing
                        for (std::size_t n = 1; n < s.size() && (i == 0 || i > flagCount); ++n)
                            assert(compare(run, {s.substr(0, n), s.substr(n)}) == one);
                    }
    };
    for (const std::string_view s : requests)
        test(Type::Request, s);
    for (const std::string_view s : responses)
        test(Type::Response, s);

    // The inputs reach every error that C can give here, so errc lacks none and has none too many.
    std::sort(codesSeen.begin(), codesSeen.end());
    codesSeen.erase(std::unique(codesSeen.begin(), codesSeen.end()), codesSeen.end());
    std::vector<int> expected;
    for (const errc e : {errc::strict, errc::lf_expected, errc::unexpected_content_length, errc::closed_connection,
                         errc::invalid_method, errc::invalid_url, errc::invalid_constant, errc::invalid_version,
                         errc::invalid_header_token, errc::invalid_content_length, errc::invalid_chunk_size,
                         errc::invalid_status, errc::invalid_eof_state, errc::invalid_transfer_encoding,
                         errc::paused_h2_upgrade, errc::cr_expected, errc::unexpected_space})
        expected.push_back(static_cast<int>(e));
    assert(codesSeen == expected);
}

// Random damage to the inputs above, the same in every run.
void testDamagedInput()
{
    std::uint32_t seed = 1;
    const auto random = [&seed](std::size_t n) {
        seed = seed * 1664525u + 1013904223u;
        return static_cast<std::size_t>(seed >> 8) % n;
    };
    const std::string_view parts[] = {"\r", "\n", "\r\n", "\r\n\r\n", " ", "\t", ":", ",", ";", "=", "\"", "\\", "0", "5", "f",
                                      "\0"sv, "\x7f", "\xff", "/", "?", "#", "@", "chunked", "close", "keep-alive", "upgrade",
                                      "Content-Length: 5\r\n", "Transfer-Encoding: chunked\r\n", "Connection: close\r\n",
                                      "Upgrade: x\r\n", "0\r\n\r\n", "GET / HTTP/1.1\r\n\r\n", "HTTP/1.1 200 OK\r\n"};
    constexpr std::size_t nRequests = sizeof requests / sizeof *requests, nResponses = sizeof responses / sizeof *responses;
    for (int i = 0; i < 30000; ++i) {
        const Type type = static_cast<Type>(random(3));
        const bool request = type == Type::Request || (type == Type::Both && random(2));
        const auto pick = [&] { return request ? requests[random(nRequests)] : responses[random(nResponses)]; };
        std::string s(pick());
        if (random(3) == 0)
            s += pick();
        for (std::size_t n = random(4); n > 0; --n) {
            const std::size_t at = random(s.size() + 1);
            if (random(2))
                s.erase(at, random(4));
            if (random(3))
                s.insert(at, parts[random(sizeof parts / sizeof *parts)]);
        }
        const std::string_view methods[] = {"", "", "HEAD", "CONNECT"};
        const unsigned flags = random(2) ? 0 : static_cast<unsigned>(random(allFlags + 1));
        const Run run = {type, flags, methods[random(4)], random(2) != 0};
        const Outcome one = compare(run, {s});
        const std::size_t a = random(s.size() + 1), b = a + random(s.size() - a + 1);
        const std::string_view v = s;
        assert(compare(run, {v.substr(0, a), v.substr(a, b - a), v.substr(b)}) == one);
    }
}

// ---- What the README promises ----

std::optional<Message> readOne(std::string_view s, const Options& o = {}, Type type = Type::Request)
{
    Parser p(type, o);
    Input in = s;
    return orThrow(p.read(in));
}

// The error of a stream, and its place.
std::pair<std::error_code, std::uint64_t> errorOf(std::string_view s, const Options& o = {}, Type type = Type::Request)
{
    Parser p(type, o);
    Input in = s;
    for (;;) {
        const auto m = p.read(in);
        if (!m)
            return {m.error().code, m.error().offset};
        assert(*m);
    }
}

void testSmuggling()
{
    const struct {
        std::string_view headers;
        errc code;
        std::uint64_t offset; // in `headers`
    } refused[] = {
        {"Content-Length: 5\r\nTransfer-Encoding: chunked\r\n\r\n", errc::invalid_transfer_encoding, 37},
        {"Transfer-Encoding: chunked\r\nContent-Length: 5\r\n\r\n", errc::invalid_content_length, 43},
        {"Content-Length: 5\r\nContent-Length: 6\r\n\r\n", errc::unexpected_content_length, 35},
        {"Content-Length: 5\r\nContent-Length: 5\r\n\r\n", errc::unexpected_content_length, 35},
        {"Content-Length: +5\r\n\r\n", errc::invalid_content_length, 16},
        {"Content-Length: 18446744073709551616\r\n\r\n", errc::invalid_content_length, 36},
        {"Content-Length : 5\r\n\r\n", errc::invalid_header_token, 15},
        {"Transfer-Encoding : chunked\r\n\r\n", errc::invalid_header_token, 18},
        {"Transfer-Encoding: xchunked\r\n\r\n", errc::invalid_transfer_encoding, 31},
        {"Transfer-Encoding: chunked, identity\r\n\r\n", errc::invalid_transfer_encoding, 27},
        {"Transfer-Encoding: chunked\r\nTransfer-Encoding: identity\r\n\r\n", errc::invalid_transfer_encoding, 48},
        {"X: a\r\n b\r\n\r\n", errc::invalid_header_token, 6},     // a value over two lines
        {"X: a\rContent-Length: 5\r\n\r\n", errc::lf_expected, 5}, // a bare CR
        {"X: a\nContent-Length: 5\r\n\r\n", errc::cr_expected, 4}, // a bare LF
        {"X: a\r\n\nGET /", errc::invalid_header_token, 7},
        {" X: a\r\n\r\n", errc::unexpected_space, 1},
        {"X: a\0b\r\n\r\n"sv, errc::invalid_header_token, 4},
        {"Transfer-Encoding: chunked\r\n\r\n5 \r\nhello\r\n0\r\n\r\n", errc::invalid_chunk_size, 32},
        {"Transfer-Encoding: chunked\r\n\r\n0x5\r\nhello\r\n0\r\n\r\n", errc::invalid_chunk_size, 31},
        {"Transfer-Encoding: chunked\r\n\r\n10000000000000005\r\nhello", errc::invalid_chunk_size, 47},
        {"Transfer-Encoding: chunked\r\n\r\n5\nhello\r\n0\r\n\r\n", errc::cr_expected, 32},
        {"Transfer-Encoding: chunked\r\n\r\n5;a\nhello\r\n0\r\n\r\n", errc::cr_expected, 33},
        {"Transfer-Encoding: chunked\r\n\r\n5\r\nhello0\r\n\r\n", errc::strict, 38},
        {"Transfer-Encoding: chunked\r\n\r\n0\r\nContent-Length: 5\r\n\r\n", errc::invalid_content_length, 48},
    };
    const std::string start = "POST / HTTP/1.1\r\n";
    bool same = true;
    for (const auto& r : refused) {
        const auto e = errorOf(start + std::string(r.headers));
        if (e.first != r.code || e.second != start.size() + r.offset) {
            std::fprintf(stderr, "%s\ngives %s at %d\n", std::string(r.headers).c_str(), e.first.message().c_str(),
                         static_cast<int>(e.second - start.size()));
            same = false;
        }
    }
    assert(same);
    assert(errorOf("GET / HTTP/1.1\r\nConnection: close\r\n\r\nGET / HTTP/1.1\r\n\r\n").first == errc::closed_connection);
    assert(errorOf("PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n") == std::pair(make_error_code(errc::paused_h2_upgrade), std::uint64_t(24)));

    // What llhttp lets through: the caller has to look.
    const auto accepted = [](std::string_view s) { return readOne(s).value(); };
    assert(accepted("GET / HTTP/1.1\r\n\r\n").values("Host").empty());
    assert(accepted("GET / HTTP/1.1\r\nHost: a\r\nHost: b\r\n\r\n").values("hOST") == std::vector({"a"sv, "b"sv}));
    assert(accepted("GET http://a/ HTTP/1.1\r\nHost: b\r\n\r\n").url == "http://a/");
    assert(accepted("GET /%00/../%2e%2e/x HTTP/1.1\r\n\r\n").url == "/%00/../%2e%2e/x");
    assert(accepted("POST / HTTP/1.0\r\nTransfer-Encoding: chunked\r\n\r\n1\r\nx\r\n0\r\n\r\n").body == "x");
    assert(accepted("\r\n\r\nGET   /   HTTP/1.1\r\n\r\n").url == "/");
    const Message old = accepted("GET /\r\n\r\n");
    assert(old.versionMajor == 0 && old.versionMinor == 9 && old.protocol == "HTTP" && !old.keepAlive);
    assert(accepted("GET / HTTP/2.0\r\n\r\n").versionMajor == 2);
    assert(accepted("GET / RTSP/1.0\r\n\r\n").protocol == "RTSP");
}

// What each lenient option opens, and that nothing else does. The other direction is in testAgainstC.
void testLenient()
{
    const std::string post = "POST / HTTP/1.1\r\n", chunked = post + "Transfer-Encoding: chunked\r\n\r\n";
    const struct {
        bool Lenient::* option;
        std::string input;
    } opens[] = {
        {&Lenient::headers, "GET / HTTP/1.1\r\nX: a\0b\r\n\r\n"s},
        {&Lenient::headers, "GET / HTTP/1.1\r\nX: a\r\n b\r\n\r\n"},
        {&Lenient::headers, "GET / HTTP/1.1\r\nX: a\x01\nY: b\r\n\r\n"}, // a bare LF after a bad byte
        {&Lenient::headers, "GET / HTTP/1.1\r\nX:\rY: b\r\n\r\n"},
        {&Lenient::headers, "GET / HTTP/1.1\r\n X: a\r\n\r\n"},
        {&Lenient::headers, post + "Content-Length : 1\r\n\r\nx"},
        {&Lenient::headerValueRelaxed, "GET / HTTP/1.1\r\nX: a\x01\x7f\r\n\r\n"},
        {&Lenient::chunkedLength, post + "Content-Length: 5\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n"},
        {&Lenient::transferEncoding, post + "Transfer-Encoding: chunked, chunked\r\n\r\n0\r\n\r\n"},
        {&Lenient::version, "GET / HTTP/9.9\r\n\r\n"},
        {&Lenient::optionalLfAfterCr, "GET / HTTP/1.1\rX:\r\n\r"},
        {&Lenient::optionalCrBeforeLf, "GET / HTTP/1.1\r\nX: a\n\n"},
        {&Lenient::optionalCrlfAfterChunk, chunked + "1\r\nx0\r\n\r\n"},
        {&Lenient::spacesAfterChunkSize, chunked + "1  \r\nx\r\n0\r\n\r\n"},
    };
    for (const auto& o : opens) {
        for (const auto& flag : lenientFlags) {
            Options options;
            options.lenient.*flag.option = true;
            Parser p(Type::Request, options);
            Input in = o.input;
            const auto m = p.read(in);
            // The mild option is a part of the strong one.
            const bool opened = flag.option == o.option ||
                                (o.option == &Lenient::headerValueRelaxed && flag.option == &Lenient::headers);
            // A bare CR before the end of the headers waits for the next byte.
            if (opened ? !(m && (*m || o.option == &Lenient::optionalLfAfterCr)) : m.has_value()) {
                std::fprintf(stderr, "option %d on:\n%s\n", static_cast<int>(&flag - lenientFlags), o.input.c_str());
                std::abort();
            }
        }
    }

    // keepAlive and dataAfterClose: what comes after the last message.
    const std::string two = "GET /1 HTTP/1.1\r\nConnection: close\r\n\r\nGET /2 HTTP/1.1\r\n\r\n";
    Options keep, drop;
    keep.lenient.keepAlive = true;
    drop.lenient.dataAfterClose = true;
    Parser k(Type::Request, keep), d(Type::Request, drop);
    Input in = two;
    assert(orThrow(k.read(in))->url == "/1" && orThrow(k.read(in))->url == "/2" && !orThrow(k.read(in)));
    in = two;
    assert(orThrow(d.read(in))->url == "/1" && !orThrow(d.read(in)) && in.empty());

    // A space before the colon is no part of the name.
    Options lenient;
    lenient.lenient.headers = true;
    const Message m = readOne("POST / HTTP/1.1\r\nContent-Length : 1 \r\n\r\nx", lenient).value();
    assert(m.values("content-length") == std::vector({"1"sv}) && m.headers[0].name == "Content-Length");

    // Here the empty line that ends the first request is taken for a part of its first line.
    Options lf;
    lf.lenient.optionalCrBeforeLf = true;
    assert(readOne("GET /1 HTTP/1.1\n\nX: 1\n\n", lf)->headers.size() == 1);

    // Without "chunked" at the end the body has no end.
    Options te;
    te.lenient.transferEncoding = true;
    Parser p(Type::Request, te);
    in = "POST / HTTP/1.1\r\nTransfer-Encoding: x\r\n\r\nabc";
    assert(!orThrow(p.read(in)) && orThrow(p.finish())->body == "abc");
}

void testMessage()
{
    const Message m = readOne("POST /a?b=c HTTP/1.1\r\nHost: example.com\r\nX-Two: 1 \t \r\nEmpty:\r\nx-two:\t2\r\n"
                              "Transfer-Encoding: gzip, chunked\r\n\r\n3\r\nabc\r\n2;ext=\"1\"\r\nde\r\n0\r\nx-two: evil\r\n\r\n")
                          .value();
    assert(m.type == Type::Request && m.method == "POST" && m.url == "/a?b=c" && m.status == 0 && m.reason.empty());
    assert(m.protocol == "HTTP" && m.versionMajor == 1 && m.versionMinor == 1);
    assert(m.headers.size() == 5 && m.headers[1].name == "X-Two" && m.headers[1].value == "1");
    assert(m.values("X-TWO") == std::vector({"1"sv, "2"sv})); // not the trailer
    assert(m.values("empty") == std::vector({""sv}) && m.values("x-tw").empty() && m.values("x-twoo").empty() &&
           m.values("").empty());
    assert(m.body == "abcde" && m.trailers.size() == 1 && m.trailers[0].value == "evil");
    assert(m.keepAlive && !m.upgrade && !m.needsEof);

    const Message r = readOne("HTTP/1.0 404 Not Found\r\nContent-Length: 2\r\n\r\nno", {}, Type::Response).value();
    assert(r.type == Type::Response && r.method.empty() && r.url.empty() && r.status == 404 && r.reason == "Not Found");
    assert(r.versionMajor == 1 && r.versionMinor == 0 && !r.keepAlive);
}

// The body until the end of the connection, and the client's HEAD and CONNECT.
void testResponses()
{
    Parser p(Type::Response);
    Input in = "HTTP/1.1 200 OK\r\n\r\nabc";
    assert(orThrow(p.next(in)) == Event::Head && p.message().needsEof && in.size() == 3);
    assert(!orThrow(p.read(in)));
    in = "def";
    assert(!orThrow(p.read(in)));
    assert(orThrow(p.finish())->body == "abcdef");

    Parser head(Type::Response);
    head.responseTo("HEAD"); // for one response, but not for the 1xx before it
    in = "HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\nHTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\nabc";
    assert(orThrow(head.read(in))->status == 100);
    const Message m = orThrow(head.read(in)).value();
    assert(m.status == 200 && m.body.empty() && m.keepAlive && !m.needsEof);
    assert(orThrow(head.read(in))->body == "abc");

    Parser tunnel(Type::Response);
    tunnel.responseTo("CONNECT");
    in = "HTTP/1.1 407 Auth\r\nContent-Length: 2\r\n\r\nnoHTTP/1.1 200 OK\r\n\r\n\x16\x03";
    const Message refused = orThrow(tunnel.read(in)).value();
    assert(refused.status == 407 && refused.body == "no" && !refused.upgrade);
    tunnel.responseTo("CONNECT");
    assert(orThrow(tunnel.read(in))->upgrade && in.size() == 2 && in[0] == 0x16);
}

void testUpgrade()
{
    Parser p(Type::Request);
    Input in = "GET /ws HTTP/1.1\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n\r\n\x81\x05hello";
    const Message m = orThrow(p.read(in)).value();
    assert(m.upgrade && in.size() == 7 && in[0] == 0x81); // the rest belongs to the other protocol
    const auto e = p.read(in);
    assert(!e && e.error().code == errc::paused_upgrade && in.size() == 7);
    assert(!orThrow(p.finish())); // the end of the connection is no error

    // C says upgrade == 0 for a 101 without the headers, then stops as for an upgrade.
    assert(readOne("HTTP/1.1 101 x\r\n\r\n", {}, Type::Response)->upgrade);

    Parser server(Type::Request);
    server.refuseUpgrade(); // nothing to refuse: no effect
    in = "GET /1 HTTP/1.1\r\nConnection: Upgrade, HTTP2-Settings\r\nUpgrade: h2c\r\n\r\nGET /2 HTTP/1.1\r\n\r\n";
    assert(orThrow(server.read(in))->upgrade);
    server.refuseUpgrade();
    assert(orThrow(server.read(in))->url == "/2" && !orThrow(server.read(in)));

    // C reads the body of a CONNECT as the next request.
    const std::string connect = "CONNECT a:1 HTTP/1.1\r\nContent-Length: 23\r\n\r\n", evil = "GET /evil HTTP/1.1\r\n\r\n";
    llhttp_t c;
    llhttp_settings_t settings;
    llhttp_settings_init(&settings);
    int urls = 0;
    settings.on_url_complete = [](llhttp_t* q) { return ++*static_cast<int*>(q->data), 0; };
    llhttp_init(&c, HTTP_REQUEST, &settings);
    c.data = &urls;
    assert(llhttp_execute(&c, connect.data(), connect.size()) == HPE_PAUSED_UPGRADE);
    llhttp_resume_after_upgrade(&c);
    assert(llhttp_execute(&c, evil.data(), evil.size()) == HPE_OK && urls == 2);

    for (const char* framing : {"Content-Length: 23", "Transfer-Encoding: chunked"}) {
        Parser q(Type::Request);
        const std::string s = "CONNECT a:1 HTTP/1.1\r\n"s + framing + "\r\n\r\n" + evil;
        in = s;
        assert(orThrow(q.read(in))->upgrade && in.size() == evil.size());
        q.refuseUpgrade();
        const auto r = q.read(in);
        assert(!r && r.error().code == errc::unexpected_content_length && in.size() == evil.size());
        q.refuseUpgrade();
        assert(!q.read(in));
    }
}

void testTransferEncoding()
{
    const std::string evil = "GET /evil HTTP/1.1\r\n\r\n";
    const std::string upgrade = "POST /a HTTP/1.1\r\nConnection: Upgrade\r\nUpgrade: h2c\r\nTransfer-Encoding: xchunked\r\n\r\n" + evil;
    const std::string both = "POST /a HTTP/1.1\r\nContent-Length: 5\r\nTransfer-Encoding: gzip\r\n\r\nhello" + evil;

    // C lets both through: the first without a word about its body, the second with a body that never ends.
    const auto c = [](const Run& run, const std::string& s) {
        Raw raw(run);
        raw.strict = false;
        return raw.parse({s});
    };
    assert(c({Type::Request, 0, {}, true}, upgrade).messages.size() == 1 && c({Type::Request}, upgrade).messages.size() == 1);
    assert(c({Type::Request, chunkedLength}, both).messages[0].find("{helloGET /evil") != std::string::npos);

    Options o;
    o.lenient.chunkedLength = true;
    assert(errorOf(upgrade) == std::pair(make_error_code(errc::invalid_transfer_encoding), std::uint64_t(upgrade.size() - evil.size())));
    assert(errorOf(both, o).first == errc::invalid_transfer_encoding);
    Parser p(Type::Request);
    Input in = upgrade;
    assert(!p.next(in)); // no Head for it

    // With the lenient option the message is given, but its body was not read.
    o.lenient.transferEncoding = true;
    Parser q(Type::Request, o);
    in = upgrade;
    assert(orThrow(q.read(in))->upgrade);
    q.refuseUpgrade();
    assert(q.read(in).error().code == errc::unexpected_content_length);
}

// With the lenient keepAlive, C adds the digits of a Content-Length to those of a body it skipped.
// For 1xx from 104 up, C reads a body that by RFC 9112 is not there: it is the real response.
void testSkippedBody()
{
    const std::string early = "HTTP/1.1 104 x\r\nContent-Length: 3\r\n\r\nHTTP/1.1 204 y\r\n\r\n";
    Raw interim({Type::Response});
    interim.strict = false;
    assert(interim.parse({early}).last.find("error 8 ") == 0); // it goes on with "P/1.1 204 y"
    assert(wrapped({Type::Response}, {early}, false).messages.size() == 2);

    // The close is for after the real response, which C refuses.
    for (const std::string hint : {"HTTP/1.1 103 x\r\nConnection: close\r\n\r\n", "HTTP/1.0 100 x\r\n\r\n"}) {
        const std::string answer = hint + "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 1\r\n\r\nx";
        Raw closed({Type::Response});
        closed.strict = false;
        const Outcome lost = closed.parse({answer});
        assert(lost.messages.size() == 1 && lost.last.find("error 5 ") == 0); // HPE_CLOSED_CONNECTION
        Parser p(Type::Response);
        Input in = answer;
        assert(orThrow(p.read(in))->keepAlive);
        const Message m = orThrow(p.read(in)).value();
        assert(m.status == 200 && m.body == "x" && !m.keepAlive);
        in = "HTTP/1.1 200 OK\r\n\r\n"; // the close of the real response holds
        assert(p.read(in).error().code == llhttp::errc::closed_connection);
    }

    const std::string s = "HTTP/1.1 304 x\r\nContent-Length: 1\r\nConnection: close\r\n\r\n"
                          "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nabHTTP/1.1 204 x\r\n\r\n";
    const Run run = {Type::Response, keepAlive};
    Raw raw(run);
    raw.strict = false;
    const Outcome c = raw.parse({s});
    assert(c.messages.size() == 2 && c.messages[1].find("{abHTTP/1.1 2}") != std::string::npos); // 12 bytes, not 2
    assert(wrapped(run, {s}, false).messages.size() == 3);
}

void testLimits()
{
    Options o;
    o.maxHead = 20; // "HTTP" 4, "/" 1 and 15 more
    o.maxHeaders = 2;
    o.maxBody = 3;
    const auto code = [&](std::string_view s, Type type = Type::Request) {
        const std::error_code whole = errorOf(s, o, type).first;
        Parser p(type, o); // byte by byte: the same
        for (const std::string_view b : bytewise(s)) {
            Input in = b;
            if (const auto m = p.read(in); !m) {
                assert(m.error().code == whole && !p.finish() && p.finish().error().code == whole);
                return whole;
            }
        }
        std::abort();
    };
    const auto fits = [&](std::string_view s, Type type = Type::Request) { return readOne(s, o, type).has_value(); };

    assert(fits("GET /234567890123456 HTTP/1.1\r\n\r\n"));
    assert(code("GET /2345678901234567 HTTP/1.1\r\n\r\n") == errc::head_too_large);
    assert(fits("GET / HTTP/1.1\r\n12345: 1234567890\r\n\r\n"));
    assert(code("GET / HTTP/1.1\r\n123456: 1234567890\r\n\r\n") == errc::head_too_large);
    assert(code("GET / HTTP/1.1\r\n12345: 12345678901\r\n\r\n") == errc::head_too_large);
    assert(code("GET / HTTP/1.1\r\n1234567890123456") == errc::head_too_large); // a name without an end
    assert(fits("HTTP/1.1 204 1234567890123456\r\n\r\n", Type::Response));
    assert(code("HTTP/1.1 204 12345678901234567\r\n\r\n", Type::Response) == errc::head_too_large);
    assert(fits("GET / HTTP/1.1\r\na: 1\r\nb: 2\r\n\r\nGET / HTTP/1.1\r\na: 1\r\nb: 2\r\n\r\n"));
    assert(code("GET / HTTP/1.1\r\na: 1\r\nb: 2\r\nc: 3\r\n\r\n") == errc::head_too_large);

    // Trailers and chunk extensions count too, each message anew.
    o.maxHead = 5 + 17 + 7 + 5;
    const std::string chunked = "PUT / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n";
    const std::string good = chunked + "1;a=b\r\nx\r\n0\r\nT: x\r\n\r\n";
    Parser p(Type::Request, o);
    const std::string twice = good + good;
    Input in = twice;
    assert(orThrow(p.read(in)) && orThrow(p.read(in)) && !orThrow(p.read(in)));
    assert(code(chunked + "1;a=b\r\nx\r\n0\r\nT: xyz\r\n\r\n") == errc::head_too_large);
    assert(code(chunked + "1;aaaa=bb\r\n") == errc::head_too_large);
    assert(code(chunked + "1;a=\"bbbbb") == errc::head_too_large);
    assert(code(chunked + "0\r\nA:\r\nB:\r\n\r\n") == errc::head_too_large);
    o.maxHead = 100;

    assert(fits("PUT / HTTP/1.1\r\nContent-Length: 3\r\n\r\nabc") && fits(chunked + "2\r\nab\r\n1\r\nc\r\n0\r\n\r\n"));
    assert(code("PUT / HTTP/1.1\r\nContent-Length: 4\r\n\r\nabcd") == errc::body_too_large);
    assert(code(chunked + "2\r\nab\r\n2\r\ncd\r\n0\r\n\r\n") == errc::body_too_large);
    o.maxBody = 0;
    assert(fits("PUT / HTTP/1.1\r\nContent-Length: 0\r\n\r\n") && code(chunked + "1\r\nx") == errc::body_too_large);
    o.maxHeaders = 0;
    assert(fits("GET / HTTP/1.1\r\n\r\n") && code("GET / HTTP/1.1\r\na: b\r\n\r\n") == errc::head_too_large);

    // The head was already seen; the message with too much is never given.
    Parser both(Type::Request, o);
    in = "GET /1 HTTP/1.1\r\n\r\nGET /2 HTTP/1.1\r\na: b\r\n\r\n";
    assert(orThrow(both.read(in))->url == "/1");
    const auto e = both.read(in);
    assert(!e && e.error().message == "byte 38: more headers than Options::maxHeaders" && e.error().offset == 38);

    // next() gives the body away, so maxBody does not hold there.
    Parser stream(Type::Request, o);
    in = "PUT / HTTP/1.1\r\n\r\nPUT / HTTP/1.1\r\n\r\n";
    assert(orThrow(stream.next(in)) == Event::Head && orThrow(stream.next(in)) == Event::End);
    Options defaults;
    assert(defaults.maxHead == 65536 && defaults.maxHeaders == 100 && defaults.maxBody == 8388608);
    defaults.maxBody = 1;
    Parser big(Type::Request, defaults);
    in = "PUT / HTTP/1.1\r\nContent-Length: 6\r\n\r\nabc";
    assert(orThrow(big.next(in)) == Event::Head && orThrow(big.next(in)) == Event::Body && big.message().body == "abc");
    in = "def";
    assert(orThrow(big.next(in)) == Event::Body && big.message().body == "def" && orThrow(big.next(in)) == Event::End);
}

void testEmptyPieces()
{
    // C: an empty piece with NULL, such as data() of an empty std::vector, inside a url. The span that has begun is
    // forgotten, and the next bytes would give on_url(NULL, a huge length).
    llhttp_t c;
    llhttp_settings_t settings;
    llhttp_settings_init(&settings);
    settings.on_url = [](llhttp_t*, const char*, std::size_t) { return 0; };
    llhttp_init(&c, HTTP_REQUEST, &settings);
    assert(llhttp_execute(&c, "GET /a", 6) == HPE_OK && c._span_pos0 != nullptr);
    assert(llhttp_execute(&c, nullptr, 0) == HPE_OK && c._span_pos0 == nullptr);

    Parser p(Type::Request);
    std::optional<Message> m;
    for (const std::string_view b : bytewise("GET /abc HTTP/1.1\r\nName: value\r\nContent-Length: 2\r\n\r\nxy")) {
        assert(!m);
        Input none;
        assert(none.data() == nullptr && !orThrow(p.read(none)));
        Input in = b;
        m = orThrow(p.read(in));
    }
    assert(m && m->url == "/abc" && m->values("name") == std::vector({"value"sv}) && m->body == "xy");
}

void testAfterTheEnd()
{
    Input in;
    // C: finish() after an error says OK.
    llhttp_t c;
    llhttp_settings_t settings;
    llhttp_settings_init(&settings);
    llhttp_init(&c, HTTP_REQUEST, &settings);
    assert(llhttp_execute(&c, "BAD", 3) == HPE_INVALID_METHOD && llhttp_finish(&c) == HPE_OK);
    Parser bad(Type::Request);
    in = "BAD";
    assert(!bad.read(in));
    const auto e = bad.finish();
    assert(!e && e.error().code == errc::invalid_method && e.error().offset == 1 &&
           e.error().message == "byte 1: Invalid method encountered");
    try {
        orThrow(bad.finish());
        std::abort();
    } catch (const std::system_error& x) {
        assert(x.code() == errc::invalid_method && std::strstr(x.what(), "byte 1: Invalid method encountered"));
    }

    // C: finish() while paused after a complete message says that it was cut.
    settings.on_message_complete = [](llhttp_t*) { return static_cast<int>(HPE_PAUSED); };
    llhttp_init(&c, HTTP_REQUEST, &settings);
    assert(llhttp_execute(&c, "GET / HTTP/1.1\r\n\r\n", 18) == HPE_PAUSED);
    llhttp_resume(&c);
    assert(llhttp_finish(&c) == HPE_INVALID_EOF_STATE);

    // finish() at every stage of next().
    const std::string s = "PUT / HTTP/1.1\r\nContent-Length: 1\r\n\r\nx";
    for (int calls = 0; calls < 5; ++calls) {
        Parser p(Type::Request);
        in = s;
        for (int i = 0; i < calls; ++i)
            assert(p.next(in));
        const auto m = p.finish();
        if (calls == 1) // the body was still in the input
            assert(!m && m.error().code == errc::invalid_eof_state && m.error().offset == s.size() - 1);
        else
            assert(m && m->has_value() == (calls == 2)); // 2: Body was given, End was not
        assert(p.finish().error().code == (calls == 1 ? errc::invalid_eof_state : errc::closed_connection));
    }

    // The same with an upgrade: what next() has not given is not lost.
    for (int calls = 0; calls < 5; ++calls) {
        Parser p(Type::Request);
        in = "PUT / HTTP/1.1\r\nConnection: Upgrade\r\nUpgrade: x\r\nContent-Length: 1\r\n\r\nxrest";
        for (int i = 0; i < calls; ++i)
            assert(p.next(in).has_value() == (i < 3)); // Head, Body, End, paused_upgrade
        const auto m = p.finish();
        assert(calls == 1 ? !m : m && m->has_value() == (calls == 2));
    }
    Parser tunnel(Type::Response);
    tunnel.responseTo("CONNECT");
    in = "HTTP/1.1 200 OK\r\n\r\n";
    assert(orThrow(tunnel.next(in)) == Event::Head && orThrow(tunnel.finish())->upgrade);

    // next() may take over from read(), and read() from next().
    Parser late(Type::Request);
    in = "PUT / HTTP/1.1\r\nContent-Length: 3\r\n\r\nab";
    assert(!orThrow(late.read(in)));
    in = "c";
    assert(orThrow(late.next(in)) == Event::Body && late.message().body == "abc" && orThrow(late.next(in)) == Event::End);
    Parser p(Type::Request);
    in = s;
    assert(orThrow(p.next(in)) == Event::Head && p.message().values("content-length").size() == 1);
    assert(orThrow(p.read(in))->body == "x");
    in = "GET / HTTP/1.1\r\n\r\n";
    assert(orThrow(p.next(in)) == Event::Head && in.empty()); // empty, but not the end of the message
    assert(orThrow(p.next(in)) == Event::End && orThrow(p.next(in)) == Event::NeedInput);
}

void testMove()
{
    static_assert(std::is_nothrow_move_constructible_v<Parser> && !std::is_copy_constructible_v<Parser>);
    std::vector<Parser> parsers;
    const std::string s = "PUT /abc HTTP/1.1\r\nLonger-Than-The-Small-Buffer: x\r\nContent-Length: 2\r\n\r\nxy";
    parsers.emplace_back(Type::Request);
    std::optional<Message> m;
    for (const std::string_view b : bytewise(s)) {
        Input in = b;
        m = orThrow(parsers.front().read(in));
        parsers.emplace_back(Type::Request); // moves the first one from time to time
        Parser& same = parsers.front();
        parsers.front() = std::move(same);
    }
    assert(m && m->url == "/abc" && m->headers[0].name == "Longer-Than-The-Small-Buffer" && m->body == "xy");

    Parser from(Type::Request);
    Parser to = std::move(from);
    Input in = "GET / HTTP/1.1\r\n\r\n";
    from.responseTo("HEAD");
    from.refuseUpgrade();
    assert(from.message().url.empty());
    for (const std::error_code code : {from.read(in).error().code, from.next(in).error().code, from.finish().error().code})
        assert(code == std::errc::invalid_argument);
    assert(in.size() == 18 && orThrow(to.read(in)));
}

void testNoMemory()
{
#if !defined(_ITERATOR_DEBUG_LEVEL) || _ITERATOR_DEBUG_LEVEL == 0 // else moving a string may allocate: std::terminate
    const std::string longText(100, 'x');
    const std::string s = "PUT /" + longText + " HTTP/1.1\r\n" + longText + ": " + longText +
                          "\r\nTransfer-Encoding: chunked\r\n\r\n64\r\n" + longText + "\r\n0\r\nT: " + longText + "\r\n\r\n";
    int failures = 0;
    for (long n = 0;; ++n) {
        Parser p(Type::Request);
        Input in = s;
        try {
            failAfter = n;
            const auto m = p.read(in);
            failAfter = -1;
            assert(m && *m && (*m)->body == longText);
            break; // no allocation left to fail
        } catch (const std::bad_alloc&) {
            assert(failAfter == -1);
            ++failures;
        }
        const auto e = p.read(in);
        assert(!e && e.error().code == std::errc::not_enough_memory && p.finish().error().code == e.error().code);
    }
#ifdef __MINGW32__ // std::string allocates inside the DLL of libstdc++, which does not see our operator new
    assert(failures >= 1);
#else
    assert(failures >= 6); // url, two names, two values, body
#endif
#endif
}

void testErrors()
{
    for (int i = -1; i < 60; ++i) { // the names are those of C; it calls abort() for the others
        const bool known = [&] {
            switch (i) {
#define KNOWN(number, name, text) case number:
                HTTP_ERRNO_MAP(KNOWN)
#undef KNOWN
                return true;
            }
            return false;
        }();
        assert(llhttp::category().message(i) ==
               (known ? llhttp_errno_name(static_cast<llhttp_errno_t>(i)) : "unknown error"));
    }
    const std::error_code code = errc::head_too_large;
    assert(code.message() == "head too large" && make_error_code(errc::body_too_large).message() == "body too large");
    assert(code.category().name() == "llhttp"sv && code != errc::body_too_large);
}

void testInput()
{
    static_assert(!std::is_constructible_v<Input, const char*> && !std::is_constructible_v<Input, char*> &&
                  !std::is_constructible_v<Input, std::nullptr_t>);
    static_assert(!std::is_constructible_v<Input, char (&)[8]> && std::is_constructible_v<Input, const char (&)[8]>);
    assert(Input("ab\0cd").size() == 5 && Input("").empty());
    const std::vector<std::uint8_t> bytes = {'a', 'b'};
    assert(Input(bytes).size() == 2 && Input(bytes.data(), bytes.size()).size() == 2);
}

int main()
{
#ifdef _MSC_VER // a failed assert prints and exits instead of opening a dialog
    _set_error_mode(_OUT_TO_STDERR);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
#endif
    testErrors();
    testInput();
    testMessage();
    testSmuggling();
    testLenient();
    testResponses();
    testUpgrade();
    testTransferEncoding();
    testSkippedBody();
    testLimits();
    testEmptyPieces();
    testAfterTheEnd();
    testMove();
    testNoMemory();
    testAgainstC();
    testDamagedInput();
    std::puts("ok");
}
