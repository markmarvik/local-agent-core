#include "json.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>

namespace la {

namespace {

void append_utf8(std::string& out, unsigned cp) {
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

struct Parser {
    const std::string& s;
    std::size_t i = 0;
    int depth = 0;

    explicit Parser(const std::string& text) : s(text) {}

    [[noreturn]] void fail(const std::string& msg) const {
        throw std::runtime_error("json: " + msg + " at offset " + std::to_string(i));
    }

    void skip_ws() {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) ++i;
    }

    char peek() {
        if (i >= s.size()) fail("unexpected end of input");
        return s[i];
    }

    char get() {
        char c = peek();
        ++i;
        return c;
    }

    void expect(char c) {
        if (get() != c) fail(std::string("expected '") + c + "'");
    }

    void literal(const char* word) {
        std::size_t n = 0;
        while (word[n]) ++n;
        if (i + n > s.size() || s.compare(i, n, word) != 0) fail("invalid literal");
        i += n;
    }

    unsigned hex4() {
        unsigned v = 0;
        for (int k = 0; k < 4; ++k) {
            char c = get();
            v <<= 4;
            if (c >= '0' && c <= '9') v += static_cast<unsigned>(c - '0');
            else if (c >= 'a' && c <= 'f') v += static_cast<unsigned>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v += static_cast<unsigned>(c - 'A' + 10);
            else fail("bad \\u escape");
        }
        return v;
    }

    std::string parse_string() {
        expect('"');
        std::string out;
        for (;;) {
            char c = get();
            if (c == '"') return out;
            if (c == '\\') {
                char e = get();
                switch (e) {
                    case '"': out += '"'; break;
                    case '\\': out += '\\'; break;
                    case '/': out += '/'; break;
                    case 'b': out += '\b'; break;
                    case 'f': out += '\f'; break;
                    case 'n': out += '\n'; break;
                    case 'r': out += '\r'; break;
                    case 't': out += '\t'; break;
                    case 'u': {
                        unsigned cp = hex4();
                        if (cp >= 0xD800 && cp <= 0xDBFF) {
                            if (i + 1 >= s.size() || s[i] != '\\' || s[i + 1] != 'u') fail("unpaired surrogate");
                            i += 2;
                            unsigned lo = hex4();
                            if (lo < 0xDC00 || lo > 0xDFFF) fail("bad low surrogate");
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                            fail("unpaired surrogate");
                        }
                        append_utf8(out, cp);
                        break;
                    }
                    default: fail("bad escape");
                }
            } else if (static_cast<unsigned char>(c) < 0x20) {
                fail("control character in string");
            } else {
                out += c;
            }
        }
    }

    Json parse_number() {
        std::size_t start = i;
        if (peek() == '-') ++i;
        if (i >= s.size() || s[i] < '0' || s[i] > '9') fail("invalid number");
        while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
        if (i < s.size() && s[i] == '.') {
            ++i;
            if (i >= s.size() || s[i] < '0' || s[i] > '9') fail("invalid number");
            while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
        }
        if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
            ++i;
            if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
            if (i >= s.size() || s[i] < '0' || s[i] > '9') fail("invalid number");
            while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
        }
        std::string tok = s.substr(start, i - start);
        double v = std::strtod(tok.c_str(), nullptr);
        if (!std::isfinite(v)) fail("number out of range");
        return Json(v);
    }

    Json parse_array() {
        expect('[');
        if (++depth > 64) fail("nesting exceeds 64 levels");
        Json j = Json::array();
        skip_ws();
        if (peek() == ']') {
            get();
            --depth;
            return j;
        }
        for (;;) {
            j.push_back(parse_value());
            skip_ws();
            char c = get();
            if (c == ']') {
                --depth;
                return j;
            }
            if (c != ',') fail("expected ',' or ']'");
        }
    }

    Json parse_object() {
        expect('{');
        if (++depth > 64) fail("nesting exceeds 64 levels");
        Json j = Json::object();
        skip_ws();
        if (peek() == '}') {
            get();
            --depth;
            return j;
        }
        for (;;) {
            skip_ws();
            if (peek() != '"') fail("expected object key");
            std::string key = parse_string();
            skip_ws();
            expect(':');
            j.set(key, parse_value());
            skip_ws();
            char c = get();
            if (c == '}') {
                --depth;
                return j;
            }
            if (c != ',') fail("expected ',' or '}'");
        }
    }

    Json parse_value() {
        skip_ws();
        char c = peek();
        switch (c) {
            case '{': return parse_object();
            case '[': return parse_array();
            case '"': return Json(parse_string());
            case 't': literal("true"); return Json(true);
            case 'f': literal("false"); return Json(false);
            case 'n': literal("null"); return Json(nullptr);
            default: return parse_number();
        }
    }
};

void dump_to(const Json& j, std::string& out, int indent, int depth) {
    auto pad = [&](int d) {
        if (indent >= 0) {
            out += '\n';
            out.append(static_cast<std::size_t>(indent) * d, ' ');
        }
    };
    switch (j.type()) {
        case Json::Type::Null: out += "null"; break;
        case Json::Type::Bool: out += j.as_bool() ? "true" : "false"; break;
        case Json::Type::Number: {
            double v = j.as_number();
            if (!std::isfinite(v)) {
                out += "null";
                break;
            }
            if (std::fabs(v) < 9.0e15 &&
                v == static_cast<double>(static_cast<long long>(v))) {
                out += std::to_string(static_cast<long long>(v));
            } else {
                char buf[32];
                std::snprintf(buf, sizeof(buf), "%.17g", v);
                out += buf;
            }
            break;
        }
        case Json::Type::String: {
            out += '"';
            for (char c : j.as_string()) {
                switch (c) {
                    case '"': out += "\\\""; break;
                    case '\\': out += "\\\\"; break;
                    case '\b': out += "\\b"; break;
                    case '\f': out += "\\f"; break;
                    case '\n': out += "\\n"; break;
                    case '\r': out += "\\r"; break;
                    case '\t': out += "\\t"; break;
                    default:
                        if (static_cast<unsigned char>(c) < 0x20) {
                            char buf[8];
                            std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                            out += buf;
                        } else {
                            out += c;
                        }
                }
            }
            out += '"';
            break;
        }
        case Json::Type::Array: {
            if (j.size() == 0) {
                out += "[]";
                break;
            }
            out += '[';
            for (std::size_t k = 0; k < j.size(); ++k) {
                if (k) out += ',';
                pad(depth + 1);
                dump_to(j.at(k), out, indent, depth + 1);
            }
            pad(depth);
            out += ']';
            break;
        }
        case Json::Type::Object: {
            if (j.size() == 0) {
                out += "{}";
                break;
            }
            out += '{';
            bool first = true;
            for (const auto& kv : j.items()) {
                if (!first) out += ',';
                first = false;
                pad(depth + 1);
                dump_to(Json(kv.first), out, indent, depth + 1);
                out += indent >= 0 ? ": " : ":";
                dump_to(kv.second, out, indent, depth + 1);
            }
            pad(depth);
            out += '}';
            break;
        }
    }
}

}  // namespace

std::string Json::dump(int indent) const {
    std::string out;
    dump_to(*this, out, indent, 0);
    return out;
}

Json Json::parse(const std::string& text) {
    Parser p(text);
    Json v = p.parse_value();
    p.skip_ws();
    if (p.i != text.size()) p.fail("trailing data");
    return v;
}

}  // namespace la
