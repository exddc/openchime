#include <cstring>
#include <memory>
#include <string>

#include "doctest.h"
#include "oc/http/http.h"

namespace {

oc::http::HttpReadFn ReaderFromString(const std::string &raw, std::size_t chunk_size = 64) {
    auto offset = std::make_shared<std::size_t>(0);
    return [raw, offset, chunk_size](char *buffer, std::size_t length) -> int {
        if (*offset >= raw.size()) {
            return 0;
        }
        const std::size_t remaining = raw.size() - *offset;
        const std::size_t take = remaining < length ? remaining : length;
        const std::size_t actual = take < chunk_size ? take : chunk_size;
        std::memcpy(buffer, raw.data() + *offset, actual);
        *offset += actual;
        return static_cast<int>(actual);
    };
}

} // namespace

TEST_SUITE("http_parse") {
    TEST_CASE("parses a GET request and strips the query string") {
        const auto parsed =
            oc::http::ParseHttpRequest("GET /api/v1/config/core?x=1 HTTP/1.1\r\nHost: chime.local\r\n\r\n");
        REQUIRE(parsed.success);
        CHECK(parsed.request.method == "GET");
        CHECK(parsed.request.path == "/api/v1/config/core");
        CHECK(parsed.request.body.empty());
    }

    TEST_CASE("parses POST body using Content-Length") {
        const auto parsed =
            oc::http::ParseHttpRequest("POST /api/v1/config/core HTTP/1.1\r\nContent-Length: 2\r\n\r\n{}");
        REQUIRE(parsed.success);
        CHECK(parsed.request.method == "POST");
        CHECK(parsed.request.body == "{}");
    }

    TEST_CASE("rejects malformed request lines") {
        CHECK_FALSE(oc::http::ParseHttpRequest("GET\r\n\r\n").success);
        CHECK_FALSE(oc::http::ParseHttpRequest("GET / HTTP/1.1 extra\r\n\r\n").success);
        CHECK_FALSE(oc::http::ParseHttpRequest("GET / HTTP/2.0\r\n\r\n").success);
        CHECK_FALSE(oc::http::ParseHttpRequest("get / HTTP/1.1\r\n\r\n").success);
    }

    TEST_CASE("rejects invalid Content-Length") {
        CHECK_FALSE(oc::http::ParseHttpRequest("POST / HTTP/1.1\r\nContent-Length: -1\r\n\r\n").success);
        CHECK_FALSE(oc::http::ParseHttpRequest("POST / HTTP/1.1\r\nContent-Length: abc\r\n\r\n").success);
        CHECK_FALSE(oc::http::ParseHttpRequest("POST / HTTP/1.1\r\nContent-Length: 1 2\r\n\r\n").success);
        CHECK_FALSE(oc::http::ParseHttpRequest("POST / HTTP/1.1\r\nContent-Length: +8\r\n\r\n").success);
        CHECK_FALSE(oc::http::ParseHttpRequest("POST / HTTP/1.1\r\nContent-Length: 4\r\nContent-Length: 4\r\n\r\nxxxx")
                        .success);
    }

    TEST_CASE("rejects oversized bodies") {
        const std::string too_big = std::to_string(oc::http::kMaxBodyBytes + 1);
        const auto parsed =
            oc::http::ParseHttpRequest("POST /upload HTTP/1.1\r\nContent-Length: " + too_big + "\r\n\r\n");
        CHECK_FALSE(parsed.success);
        CHECK(parsed.error == "request body too large");
    }

    TEST_CASE("rejects incomplete bodies") {
        const auto parsed = oc::http::ParseHttpRequest("POST / HTTP/1.1\r\nContent-Length: 8\r\n\r\nshort");
        CHECK_FALSE(parsed.success);
        CHECK(parsed.error == "incomplete request body");
    }

    TEST_CASE("rejects every Transfer-Encoding header") {
        CHECK_FALSE(oc::http::ParseHttpRequest("POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n").success);
        const auto identity = oc::http::ParseHttpRequest("POST / HTTP/1.1\r\nTransfer-Encoding: identity\r\n\r\n");
        CHECK_FALSE(identity.success);
        CHECK(identity.error == "unsupported transfer encoding");
    }

    TEST_CASE("rejects path traversal and encoded separators") {
        CHECK_FALSE(oc::http::ParseHttpRequest("GET /../../etc/passwd HTTP/1.1\r\n\r\n").success);
        CHECK_FALSE(oc::http::ParseHttpRequest("GET /assets/%2e%2e/secret HTTP/1.1\r\n\r\n").success);
        CHECK_FALSE(oc::http::ParseHttpRequest("GET /assets/%2fetc/passwd HTTP/1.1\r\n\r\n").success);
        CHECK_FALSE(oc::http::ParseHttpRequest("GET /assets/%00hidden HTTP/1.1\r\n\r\n").success);
    }

    TEST_CASE("rejects malformed headers") {
        CHECK_FALSE(oc::http::ParseHttpRequest("GET / HTTP/1.1\r\nNotAHeader\r\n\r\n").success);
        CHECK_FALSE(oc::http::ParseHttpRequest("GET / HTTP/1.1\r\n : empty-name\r\n\r\n").success);
        CHECK_FALSE(oc::http::ParseHttpRequest("GET / HTTP/1.1\r\n folded: no\r\n\r\n").success);
    }

    TEST_CASE("rejects a blank line inside the header block") {
        const auto parsed = oc::http::ParseHttpRequest("GET / HTTP/1.1\r\nHost: chime.local\r\n\nAccept: */*\r\n\r\n");
        CHECK_FALSE(parsed.success);
        CHECK(parsed.error == "invalid header");
    }

    TEST_CASE("streaming reader enforces the same limits") {
        oc::http::HttpRequest request;
        std::string error;
        const std::string raw = "POST /api HTTP/1.1\r\nContent-Type: application/json\r\nContent-Length: 2\r\n\r\n{}";
        REQUIRE(oc::http::ReadHttpRequest(ReaderFromString(raw, 7), &request, &error));
        CHECK(request.body == "{}");
        CHECK(request.has_content_type);
        CHECK(request.content_type == "application/json");

        CHECK_FALSE(oc::http::ReadHttpRequest(ReaderFromString("POST / HTTP/1.1\r\nContent-Length: xyz\r\n\r\n"),
                                              &request, &error));
        CHECK(error == "invalid Content-Length");
    }

    TEST_CASE("streaming reader reports Content-Length before reading the body") {
        oc::http::HttpRequest request;
        std::string error;
        const std::string raw = "PUT /sound HTTP/1.1\r\nContent-Length: 300\r\n\r\n" + std::string(300, 'a');
        const auto source = ReaderFromString(raw, 16);
        std::size_t bytes_read = 0;
        const oc::http::HttpReadFn reader = [&](char *buffer, std::size_t length) {
            const int bytes = source(buffer, length);
            bytes_read += bytes > 0 ? static_cast<std::size_t>(bytes) : 0;
            return bytes;
        };
        std::size_t reported = 0;
        std::size_t bytes_read_when_reported = 0;
        REQUIRE(oc::http::ReadHttpRequest(reader, &request, &error, [&](std::size_t content_length) {
            reported = content_length;
            bytes_read_when_reported = bytes_read;
        }));
        CHECK(reported == 300);
        CHECK(bytes_read_when_reported < raw.size());
        CHECK(request.body.size() == 300);
    }

    TEST_CASE("streaming reader rejects Transfer-Encoding and TE plus Content-Length") {
        oc::http::HttpRequest request;
        std::string error;
        CHECK_FALSE(oc::http::ReadHttpRequest(
            ReaderFromString("POST / HTTP/1.1\r\nTransfer-Encoding: identity\r\n\r\n", 5), &request, &error));
        CHECK(error == "unsupported transfer encoding");

        CHECK_FALSE(oc::http::ReadHttpRequest(
            ReaderFromString("POST / HTTP/1.1\r\nTransfer-Encoding: identity\r\nContent-Length: 2\r\n\r\n{}", 7),
            &request, &error));
        CHECK(error == "unsupported transfer encoding");
    }

    TEST_CASE("parses Cookie and CSRF headers onto the request") {
        const auto parsed = oc::http::ParseHttpRequest(
            "POST /api/v1/config/core HTTP/1.1\r\nCookie: chime_session=abc; chime_csrf=def\r\n"
            "X-CSRF-Token: def\r\nContent-Length: 2\r\n\r\n{}");
        REQUIRE(parsed.success);
        CHECK(oc::http::RequestHeader(parsed.request, "cookie") == "chime_session=abc; chime_csrf=def");
        CHECK(oc::http::RequestHeader(parsed.request, "X-CSRF-Token") == "def");
        CHECK(parsed.request.body == "{}");
    }

    TEST_CASE("formats Set-Cookie headers and 401 status text") {
        oc::http::HttpResponse response;
        response.status = 401;
        response.body = "{\"error\":\"unauthorized\"}";
        response.set_cookies.push_back("chime_session=abc; Path=/; HttpOnly; Secure; SameSite=Strict");
        const std::string raw = oc::http::FormatHttpResponse(response);
        CHECK(raw.find("HTTP/1.1 401 Unauthorized\r\n") == 0);
        CHECK(raw.find("Set-Cookie: chime_session=abc; Path=/; HttpOnly; Secure; SameSite=Strict\r\n") !=
              std::string::npos);
        CHECK(raw.find("Connection: close\r\n") != std::string::npos);
    }

    TEST_CASE("formats responses with connection close") {
        oc::http::HttpResponse response;
        response.status = 400;
        response.body = "{\"error\":\"bad_request\"}";
        const std::string raw = oc::http::FormatHttpResponse(response);
        CHECK(raw.find("HTTP/1.1 400 Bad Request\r\n") == 0);
        CHECK(raw.find("Connection: close\r\n") != std::string::npos);
        CHECK(raw.find("Content-Length: " + std::to_string(response.body.size()) + "\r\n") != std::string::npos);
        CHECK(raw.find("\r\n\r\n{\"error\":\"bad_request\"}") != std::string::npos);
    }

    TEST_CASE("rejects NUL bytes in headers via streaming reader while allowing binary NUL bodies") {
        std::string nul_header = "GET / HTTP/1.1\r\nHost: chime.local\r\nX-Test: a";
        nul_header.push_back('\0');
        nul_header += "b\r\n\r\n";

        oc::http::HttpRequest request;
        std::string error;
        CHECK_FALSE(oc::http::ReadHttpRequest(ReaderFromString(nul_header, 5), &request, &error));
        CHECK(error == "invalid request");

        std::string binary_body("RIFF\0\0\0\0WAVE", 12);
        std::string raw_binary =
            "POST /api/v1/sounds HTTP/1.1\r\nContent-Type: audio/wav\r\nContent-Length: 12\r\n\r\n" + binary_body;
        const auto parsed = oc::http::ParseHttpRequest(raw_binary);
        REQUIRE(parsed.success);
        CHECK(parsed.request.body == binary_body);
    }

    TEST_CASE("enforces strict CRLF lines and RFC 9110 header field names") {
        CHECK_FALSE(oc::http::ParseHttpRequest("GET / HTTP/1.1\r\nHost : chime.local\r\n\r\n").success);
        CHECK_FALSE(oc::http::ParseHttpRequest("GET / HTTP/1.1\r\nBad(Name): value\r\n\r\n").success);
        CHECK_FALSE(oc::http::ParseHttpRequest("GET / HTTP/1.1\nHost: chime.local\r\n\r\n").success);
        CHECK_FALSE(oc::http::ParseHttpRequest("GET / HTTP/1.1\r\nHost: chime.local\nX-Evil: 1\r\n\r\n").success);
        CHECK_FALSE(oc::http::ParseHttpRequest("GET / HTTP/1.1\r\nHost: chime.local\rX-Evil: 1\r\n\r\n").success);
    }

    TEST_CASE("blocks CRLF header injection and formats extended status texts") {
        oc::http::HttpResponse response;
        response.status = 413;
        response.content_type = "text/plain\r\nX-Injected: bad";
        response.cache_control = "no-cache\nX-Injected-2: bad";
        response.set_cookies = {
            "session=ok; Path=/; HttpOnly",
            "evil=1\r\nSet-Cookie: hijacked=1",
        };
        response.body = "too large";

        const std::string raw = oc::http::FormatHttpResponse(response);
        CHECK(raw.find("HTTP/1.1 413 Content Too Large\r\n") == 0);
        CHECK(raw.find("Content-Type: application/octet-stream\r\n") != std::string::npos);
        CHECK(raw.find("Cache-Control: no-store\r\n") != std::string::npos);
        CHECK(raw.find("Set-Cookie: session=ok; Path=/; HttpOnly\r\n") != std::string::npos);
        CHECK(raw.find("X-Injected") == std::string::npos);
        CHECK(raw.find("hijacked") == std::string::npos);

        oc::http::HttpResponse created;
        created.status = 201;
        created.body = "{}";
        CHECK(oc::http::FormatHttpResponse(created).find("HTTP/1.1 201 Created\r\n") == 0);

        oc::http::HttpResponse no_content;
        no_content.status = 204;
        no_content.body.clear();
        CHECK(oc::http::FormatHttpResponse(no_content).find("HTTP/1.1 204 No Content\r\n") == 0);
    }
}
