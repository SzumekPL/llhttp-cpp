#ifdef _WIN32
#include <windows.h> // without NOMINMAX on purpose: its min/max macros must not break llhttp.hpp
#endif
#include <llhttp.hpp>

int main()
{
    llhttp::Parser parser(llhttp::Type::Request);
    llhttp::Input in = "GET /a HTTP/1.1\r\nHost: example.com\r\n\r\n";
    const auto m = parser.read(in);
    return m && *m && (*m)->url == "/a" && (*m)->values("host").size() == 1 ? 0 : 1;
}
