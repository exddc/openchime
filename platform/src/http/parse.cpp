#include "oc/http/http.h"

#include <algorithm>
#include <array>
#include <limits>
#include <map>
#include <utility>

#include "oc/util/strings.h"

namespace oc::http {
namespace {

bool IsAlphaUpper(char c) {
    return c >= 'A' && c <= 'Z';
}

bool IsDigit(char c) {
    return c >= '0' && c <= '9';
}

bool IsTchar(char c) {
    const auto u = static_cast<unsigned char>(c);
    if ((u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z') || (u >= '0' && u <= '9')) {
        return true;
    }
    switch (c) {
    case '!':
    case '#':
    case '$':
    case '%':
    case '&':
    case '\'':
    case '*':
    case '+':
    case '-':
    case '.':
    case '^':
    case '_':
    case '`':
    case '|':
    case '~':
        return true;
    default:
        return false;
    }
}

bool ContainsNul(std::string_view value) {
    return value.find('\0') != std::string_view::npos;
}

bool ContainsCrOrLf(std::string_view value) {
    return value.find('\r') != std::string_view::npos || value.find('\n') != std::string_view::npos;
}

bool HasUnsafeHeaderChars(std::string_view value) {
    for (const char c : value) {
        if (c == '\r' || c == '\n' || c == '\0') {
            return true;
        }
    }
    return false;
}

std::string_view TrimOws(std::string_view value) {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
        value.remove_prefix(1);
    }
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) {
        value.remove_suffix(1);
    }
    return value;
}

bool HasUnsafeEncodedPath(std::string_view path) {
    const std::string lowered = oc::util::ToLower(std::string(path));
    return lowered.find("%2e") != std::string::npos || lowered.find("%2f") != std::string::npos ||
           lowered.find("%5c") != std::string::npos || lowered.find("%00") != std::string::npos;
}

bool HasDotDotSegment(std::string_view path) {
    std::size_t start = 0;
    while (start <= path.size()) {
        const std::size_t slash = path.find('/', start);
        const std::size_t end = slash == std::string_view::npos ? path.size() : slash;
        if (end - start == 2 && path[start] == '.' && path[start + 1] == '.') {
            return true;
        }
        if (slash == std::string_view::npos) {
            break;
        }
        start = slash + 1;
    }
    return false;
}

bool IsSafeRequestPath(std::string_view path, std::string *error) {
    if (path.empty() || path[0] != '/') {
        if (error != nullptr) {
            *error = "invalid path";
        }
        return false;
    }
    if (ContainsNul(path) || HasUnsafeEncodedPath(path) || HasDotDotSegment(path)) {
        if (error != nullptr) {
            *error = "invalid path";
        }
        return false;
    }
    for (const char c : path) {
        if (static_cast<unsigned char>(c) < 0x20 || c == '\\') {
            if (error != nullptr) {
                *error = "invalid path";
            }
            return false;
        }
    }
    return true;
}

bool ParseContentLengthValue(std::string_view text, std::size_t *value, std::string *error) {
    if (value == nullptr || error == nullptr) {
        return false;
    }
    if (text.empty()) {
        *error = "invalid Content-Length";
        return false;
    }
    unsigned long long parsed = 0;
    for (const char c : text) {
        if (!IsDigit(c)) {
            *error = "invalid Content-Length";
            return false;
        }
        const unsigned int digit = static_cast<unsigned int>(c - '0');
        if (parsed > (std::numeric_limits<unsigned long long>::max() - digit) / 10ULL) {
            *error = "request body too large";
            return false;
        }
        parsed = parsed * 10ULL + digit;
    }
    if (parsed > kMaxBodyBytes) {
        *error = "request body too large";
        return false;
    }
    *value = static_cast<std::size_t>(parsed);
    return true;
}

std::string_view StatusText(int code) {
    switch (code) {
    case 200:
        return "OK";
    case 201:
        return "Created";
    case 202:
        return "Accepted";
    case 204:
        return "No Content";
    case 301:
        return "Moved Permanently";
    case 302:
        return "Found";
    case 304:
        return "Not Modified";
    case 400:
        return "Bad Request";
    case 401:
        return "Unauthorized";
    case 403:
        return "Forbidden";
    case 404:
        return "Not Found";
    case 405:
        return "Method Not Allowed";
    case 408:
        return "Request Timeout";
    case 409:
        return "Conflict";
    case 413:
        return "Content Too Large";
    case 414:
        return "URI Too Long";
    case 415:
        return "Unsupported Media Type";
    case 429:
        return "Too Many Requests";
    case 500:
        return "Internal Server Error";
    case 501:
        return "Not Implemented";
    case 502:
        return "Bad Gateway";
    case 503:
        return "Service Unavailable";
    case 504:
        return "Gateway Timeout";
    case 507:
        return "Insufficient Storage";
    default:
        return "Error";
    }
}

HttpParseResult ParseHeaderBlock(std::string_view header_blob) {
    HttpParseResult result;
    if (header_blob.size() > kMaxHeaderBytes) {
        result.error = "request too large";
        return result;
    }
    if (ContainsNul(header_blob)) {
        result.error = "invalid request";
        return result;
    }
    if (header_blob.empty()) {
        result.error = "missing request line";
        return result;
    }

    const std::size_t first_crlf = header_blob.find("\r\n");
    const std::string_view request_line =
        first_crlf == std::string_view::npos ? header_blob : header_blob.substr(0, first_crlf);
    if (request_line.size() > kMaxRequestLineBytes) {
        result.error = "request line too long";
        return result;
    }
    if (ContainsCrOrLf(request_line)) {
        result.error = "invalid request line";
        return result;
    }

    const std::size_t first_space = request_line.find(' ');
    const std::size_t second_space =
        first_space == std::string_view::npos ? std::string_view::npos : request_line.find(' ', first_space + 1);
    if (first_space == std::string_view::npos || second_space == std::string_view::npos ||
        request_line.find(' ', second_space + 1) != std::string_view::npos) {
        result.error = "invalid request line";
        return result;
    }

    const std::string_view method = request_line.substr(0, first_space);
    std::string_view path_view = request_line.substr(first_space + 1, second_space - first_space - 1);
    const std::string_view version = request_line.substr(second_space + 1);
    if (method.empty() || method.size() > 16) {
        result.error = "invalid request line";
        return result;
    }
    for (const char c : method) {
        if (!IsAlphaUpper(c)) {
            result.error = "invalid request line";
            return result;
        }
    }
    if (version != "HTTP/1.0" && version != "HTTP/1.1") {
        result.error = "unsupported HTTP version";
        return result;
    }

    const auto query = path_view.find('?');
    if (query != std::string_view::npos) {
        path_view = path_view.substr(0, query);
    }
    if (!IsSafeRequestPath(path_view, &result.error)) {
        return result;
    }

    std::map<std::string, std::string> headers;
    std::size_t header_count = 0;
    if (first_crlf != std::string_view::npos) {
        std::size_t pos = first_crlf + 2;
        while (pos <= header_blob.size()) {
            const std::size_t next_crlf = header_blob.find("\r\n", pos);
            const std::string_view header_line = next_crlf == std::string_view::npos
                                                     ? header_blob.substr(pos)
                                                     : header_blob.substr(pos, next_crlf - pos);
            if (header_line.empty() || ContainsCrOrLf(header_line)) {
                result.error = "invalid header";
                return result;
            }
            if (header_line.size() > kMaxHeaderLineBytes) {
                result.error = "header line too long";
                return result;
            }
            if (header_line[0] == ' ' || header_line[0] == '\t') {
                result.error = "obsolete header folding is not supported";
                return result;
            }
            const std::size_t sep = header_line.find(':');
            if (sep == std::string_view::npos || sep == 0) {
                result.error = "invalid header";
                return result;
            }
            const std::string_view raw_name = header_line.substr(0, sep);
            for (const char c : raw_name) {
                if (!IsTchar(c)) {
                    result.error = "invalid header";
                    return result;
                }
            }
            ++header_count;
            if (header_count > kMaxHeaderCount) {
                result.error = "too many headers";
                return result;
            }

            std::string key;
            key.reserve(raw_name.size());
            for (const char c : raw_name) {
                key.push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c);
            }
            const std::string value(TrimOws(header_line.substr(sep + 1)));
            if (headers.find(key) != headers.end() && (key == "content-length" || key == "transfer-encoding")) {
                result.error = "duplicate " + key + " header";
                return result;
            }
            headers[std::move(key)] = value;
            if (next_crlf == std::string_view::npos) {
                break;
            }
            pos = next_crlf + 2;
        }
    }

    const auto transfer_it = headers.find("transfer-encoding");
    if (transfer_it != headers.end()) {
        result.error = "unsupported transfer encoding";
        return result;
    }

    std::size_t content_length = 0;
    const auto content_length_it = headers.find("content-length");
    if (content_length_it != headers.end()) {
        if (!ParseContentLengthValue(content_length_it->second, &content_length, &result.error)) {
            return result;
        }
    }

    result.request.method.assign(method.data(), method.size());
    result.request.path.assign(path_view.data(), path_view.size());
    result.content_length = content_length;
    const auto content_type_it = headers.find("content-type");
    result.request.has_content_type = content_type_it != headers.end();
    result.request.content_type = content_type_it != headers.end() ? content_type_it->second : "";
    result.request.headers = std::move(headers);
    result.success = true;
    return result;
}

} // namespace

bool IsSupportedHttpMethod(std::string_view method) {
    return method == "GET" || method == "POST" || method == "PUT";
}

HttpParseResult ParseHttpRequest(std::string_view raw) {
    HttpParseResult result;
    const auto headers_end = raw.find("\r\n\r\n");
    if (headers_end == std::string_view::npos) {
        if (raw.size() >= kMaxHeaderBytes) {
            result.error = "request too large";
        } else {
            result.error = "incomplete request headers";
        }
        return result;
    }
    if (headers_end > kMaxHeaderBytes) {
        result.error = "request too large";
        return result;
    }

    result = ParseHeaderBlock(raw.substr(0, headers_end));
    if (!result.success) {
        return result;
    }

    const std::size_t expected = result.content_length;
    const std::string_view body = raw.substr(headers_end + 4);
    if (body.size() < expected) {
        result.success = false;
        result.error = "incomplete request body";
        result.request = HttpRequest();
        return result;
    }
    result.request.body.assign(body.data(), expected);
    return result;
}

bool ReadHttpRequest(const HttpReadFn &read, HttpRequest *request, std::string *error,
                     const HttpHeadersParsedFn &on_headers) {
    if (!read || request == nullptr || error == nullptr) {
        if (error != nullptr) {
            *error = "invalid reader";
        }
        return false;
    }

    std::string data;
    data.reserve(2048);
    std::array<char, 2048> buffer;
    std::size_t headers_end = std::string::npos;
    while (headers_end == std::string::npos) {
        if (data.size() >= kMaxHeaderBytes) {
            *error = "request too large";
            return false;
        }

        const std::size_t remaining = kMaxHeaderBytes - data.size();
        const std::size_t to_read = std::min(buffer.size(), remaining);
        const int bytes = read(buffer.data(), to_read);
        if (bytes <= 0 || static_cast<std::size_t>(bytes) > to_read) {
            *error = "failed to read request";
            return false;
        }
        const std::size_t prev_size = data.size();
        data.append(buffer.data(), static_cast<std::size_t>(bytes));
        const std::size_t search_from = prev_size >= 3 ? prev_size - 3 : 0;
        headers_end = data.find("\r\n\r\n", search_from);
    }

    HttpParseResult parsed = ParseHeaderBlock(std::string_view(data).substr(0, headers_end));
    if (!parsed.success) {
        *error = parsed.error;
        return false;
    }

    std::string body = data.substr(headers_end + 4);
    const std::size_t content_length = parsed.content_length;
    if (on_headers) {
        on_headers(content_length);
    }
    while (body.size() < content_length) {
        const std::size_t remaining = content_length - body.size();
        const std::size_t to_read = std::min(buffer.size(), remaining);
        const int bytes = read(buffer.data(), to_read);
        if (bytes <= 0 || static_cast<std::size_t>(bytes) > to_read) {
            *error = "failed to read request body";
            return false;
        }
        body.append(buffer.data(), static_cast<std::size_t>(bytes));
    }
    if (body.size() > content_length) {
        body.resize(content_length);
    }

    parsed.request.body = std::move(body);
    *request = std::move(parsed.request);
    return true;
}

std::string FormatHttpResponse(const HttpResponse &response) {
    const std::string_view status_text = StatusText(response.status);
    const std::string_view content_type = HasUnsafeHeaderChars(response.content_type)
                                              ? std::string_view("application/octet-stream")
                                              : std::string_view(response.content_type);
    const std::string_view cache_control = HasUnsafeHeaderChars(response.cache_control)
                                               ? std::string_view("no-store")
                                               : std::string_view(response.cache_control);
    const std::string status_str = std::to_string(response.status);
    const std::string content_length_str = std::to_string(response.body.size());

    std::size_t reserve_bytes = 128 + status_str.size() + status_text.size() + content_type.size() +
                                content_length_str.size() + cache_control.size() + response.body.size();
    for (const auto &cookie : response.set_cookies) {
        if (!HasUnsafeHeaderChars(cookie)) {
            reserve_bytes += 14 + cookie.size();
        }
    }

    std::string raw;
    raw.reserve(reserve_bytes);
    raw.append("HTTP/1.1 ").append(status_str).append(" ").append(status_text).append("\r\n");
    raw.append("Content-Type: ").append(content_type).append("\r\n");
    raw.append("Content-Length: ").append(content_length_str).append("\r\n");
    raw.append("Cache-Control: ").append(cache_control).append("\r\n");
    raw.append("Connection: close\r\n");
    for (const auto &cookie : response.set_cookies) {
        if (!HasUnsafeHeaderChars(cookie)) {
            raw.append("Set-Cookie: ").append(cookie).append("\r\n");
        }
    }
    raw.append("\r\n");
    raw.append(response.body);
    return raw;
}

std::string RequestHeader(const HttpRequest &request, std::string_view name) {
    const std::string key = oc::util::ToLower(std::string(name));
    const auto it = request.headers.find(key);
    if (it == request.headers.end()) {
        return "";
    }
    return it->second;
}

} // namespace oc::http
