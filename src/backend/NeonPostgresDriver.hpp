#pragma once

/* ============================================================================
   NEON SERVERLESS POSTGRESQL DRIVER (Zero-Dependency HTTPS SQL Driver)
   Implements np::ISqlConnection over Neon's official HTTP SQL API (/sql)
   using NovaCPP's built-in np::post (WinHTTP / POSIX HTTPS).
   Automatically registers for "postgres://" and "postgresql://" schemes when
   native libpq (NOVACPP_HAS_POSTGRES) is not enabled.
   ============================================================================ */

#ifndef NOVACPP_HAS_POSTGRES

#include "../../novacpp/sql.hpp"
#include "../../novacpp/fetch.hpp"
#include "../../novacpp/html.hpp"

#include <cctype>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

namespace np {

namespace neon_detail {

struct JVal {
    enum class Type { Null, Bool, Number, String, Array, Object };
    Type type = Type::Null;
    bool boolVal = false;
    std::string rawNum;
    std::string strVal;
    std::vector<JVal> arrVal;
    std::map<std::string, JVal> objVal;

    std::string toCellString() const {
        switch (type) {
            case Type::Null:   return "";
            case Type::Bool:   return boolVal ? "true" : "false";
            case Type::Number: return rawNum;
            case Type::String: return strVal;
            default:           return "";
        }
    }
};

class JParser {
    const std::string& s;
    size_t p = 0;

    void ws() {
        while (p < s.size() && (s[p] == ' ' || s[p] == '\t' || s[p] == '\r' || s[p] == '\n')) ++p;
    }

    static void appendUtf8(std::string& out, uint32_t cp) {
        if (cp <= 0x7F) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0x10FFFF) {
            out.push_back(static_cast<char>(0xF0 | ((cp >> 18) & 0x07)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    bool hex4(uint32_t& out) {
        if (p + 4 > s.size()) return false;
        out = 0;
        for (int i = 0; i < 4; ++i) {
            char c = s[p++];
            out <<= 4;
            if (c >= '0' && c <= '9') out |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') out |= static_cast<uint32_t>(10 + c - 'a');
            else if (c >= 'A' && c <= 'F') out |= static_cast<uint32_t>(10 + c - 'A');
            else return false;
        }
        return true;
    }

    std::string parseStr() {
        std::string out;
        if (p >= s.size() || s[p] != '"') return out;
        ++p;
        while (p < s.size()) {
            char c = s[p++];
            if (c == '"') break;
            if (c == '\\' && p < s.size()) {
                char esc = s[p++];
                switch (esc) {
                    case '"':  out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/':  out.push_back('/'); break;
                    case 'b':  out.push_back('\b'); break;
                    case 'f':  out.push_back('\f'); break;
                    case 'n':  out.push_back('\n'); break;
                    case 'r':  out.push_back('\r'); break;
                    case 't':  out.push_back('\t'); break;
                    case 'u': {
                        uint32_t cp = 0;
                        if (hex4(cp)) {
                            if (cp >= 0xD800 && cp <= 0xDBFF && p + 2 <= s.size() && s[p] == '\\' && s[p + 1] == 'u') {
                                p += 2;
                                uint32_t low = 0;
                                if (hex4(low) && low >= 0xDC00 && low <= 0xDFFF) {
                                    cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                                }
                            }
                            appendUtf8(out, cp);
                        }
                        break;
                    }
                    default: out.push_back(esc); break;
                }
            } else {
                out.push_back(c);
            }
        }
        return out;
    }

public:
    explicit JParser(const std::string& input) : s(input) {}

    JVal parse() {
        ws();
        if (p >= s.size()) return {};
        char c = s[p];
        if (c == '"') {
            JVal v;
            v.type = JVal::Type::String;
            v.strVal = parseStr();
            return v;
        }
        if (c == '{') {
            JVal v;
            v.type = JVal::Type::Object;
            ++p;
            ws();
            if (p < s.size() && s[p] == '}') { ++p; return v; }
            while (p < s.size()) {
                ws();
                if (p >= s.size() || s[p] != '"') break;
                std::string k = parseStr();
                ws();
                if (p < s.size() && s[p] == ':') ++p;
                v.objVal[k] = parse();
                ws();
                if (p < s.size() && s[p] == ',') { ++p; continue; }
                if (p < s.size() && s[p] == '}') { ++p; break; }
                break;
            }
            return v;
        }
        if (c == '[') {
            JVal v;
            v.type = JVal::Type::Array;
            ++p;
            ws();
            if (p < s.size() && s[p] == ']') { ++p; return v; }
            while (p < s.size()) {
                v.arrVal.push_back(parse());
                ws();
                if (p < s.size() && s[p] == ',') { ++p; continue; }
                if (p < s.size() && s[p] == ']') { ++p; break; }
                break;
            }
            return v;
        }
        if (c == 't' && s.compare(p, 4, "true") == 0) {
            p += 4;
            JVal v;
            v.type = JVal::Type::Bool;
            v.boolVal = true;
            return v;
        }
        if (c == 'f' && s.compare(p, 5, "false") == 0) {
            p += 5;
            JVal v;
            v.type = JVal::Type::Bool;
            v.boolVal = false;
            return v;
        }
        if (c == 'n' && s.compare(p, 4, "null") == 0) {
            p += 4;
            return {};
        }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
            JVal v;
            v.type = JVal::Type::Number;
            size_t start = p;
            if (s[p] == '-') ++p;
            while (p < s.size() && std::isdigit(static_cast<unsigned char>(s[p]))) ++p;
            if (p < s.size() && s[p] == '.') {
                ++p;
                while (p < s.size() && std::isdigit(static_cast<unsigned char>(s[p]))) ++p;
            }
            if (p < s.size() && (s[p] == 'e' || s[p] == 'E')) {
                ++p;
                if (p < s.size() && (s[p] == '+' || s[p] == '-')) ++p;
                while (p < s.size() && std::isdigit(static_cast<unsigned char>(s[p]))) ++p;
            }
            v.rawNum = s.substr(start, p - start);
            return v;
        }
        return {};
    }
};

inline std::string extractHostFromUri(const std::string& uri) {
    size_t schemeEnd = uri.find("://");
    size_t start = (schemeEnd == std::string::npos) ? 0 : schemeEnd + 3;
    size_t atPos = uri.find('@', start);
    if (atPos != std::string::npos) start = atPos + 1;
    size_t end = uri.find_first_of(":/?#", start);
    if (end == std::string::npos) end = uri.size();
    return uri.substr(start, end - start);
}

inline std::string sanitizeDisplayUri(const std::string& uri) {
    size_t schemeEnd = uri.find("://");
    if (schemeEnd == std::string::npos) return uri;
    size_t atPos = uri.find('@', schemeEnd + 3);
    if (atPos == std::string::npos) return uri;
    size_t colonPos = uri.find(':', schemeEnd + 3);
    if (colonPos != std::string::npos && colonPos < atPos) {
        return uri.substr(0, colonPos + 1) + "***" + uri.substr(atPos);
    }
    return uri;
}

inline std::string buildJsonPayload(const std::string& pgSql, const std::vector<SqlValue>& params) {
    std::string json = "{\"query\":\"";
    json += escapeJsonString(pgSql);
    json += "\",\"params\":[";
    for (size_t i = 0; i < params.size(); ++i) {
        if (i > 0) json += ",";
        const auto& val = params[i];
        if (std::holds_alternative<std::nullptr_t>(val)) {
            json += "null";
        } else if (std::holds_alternative<bool>(val)) {
            json += std::get<bool>(val) ? "true" : "false";
        } else if (std::holds_alternative<int64_t>(val)) {
            json += std::to_string(std::get<int64_t>(val));
        } else if (std::holds_alternative<double>(val)) {
            json += std::to_string(std::get<double>(val));
        } else if (std::holds_alternative<std::string>(val)) {
            json += "\"";
            json += escapeJsonString(std::get<std::string>(val));
            json += "\"";
        } else if (std::holds_alternative<SqlBlob>(val)) {
            json += "\"";
            json += escapeJsonString(std::get<SqlBlob>(val).data);
            json += "\"";
        }
    }
    json += "]}";
    return json;
}

} // namespace neon_detail

class NeonPostgresConnection : public ISqlConnection {
private:
    std::string m_uri;
    std::string m_displayUri;
    std::string m_endpointUrl;
    mutable std::mutex m_mutex;

    neon_detail::JVal execHttp(const std::string& sql, const std::vector<SqlValue>& params) {
        std::string pgSql = translatePlaceholders(sql, SqlDialect::PostgreSQL);
        std::string body = neon_detail::buildJsonPayload(pgSql, params);
        std::map<std::string, std::string> headers = {
            {"Content-Type", "application/json"},
            {"Neon-Connection-String", m_uri}
        };

        auto res = np::post(m_endpointUrl, body, headers);
        if (!res.ok()) {
            throw std::runtime_error(
                "[NovaCPP Neon PostgreSQL HTTP " + std::to_string(res.status) + "] " +
                res.body.substr(0, 300)
            );
        }

        neon_detail::JParser parser(res.body);
        return parser.parse();
    }

public:
    explicit NeonPostgresConnection(const std::string& uri)
        : m_uri(uri),
          m_displayUri(neon_detail::sanitizeDisplayUri(uri)) {
        std::string host = neon_detail::extractHostFromUri(uri);
        if (host.empty()) {
            throw std::runtime_error("[NovaCPP Neon PostgreSQL] Invalid PostgreSQL connection URI (missing host).");
        }
        m_endpointUrl = "https://" + host + "/sql";
    }

    SqlDialect dialect() const override { return SqlDialect::PostgreSQL; }
    const std::string& connectionInfo() const override { return m_displayUri; }
    bool isAlive() const override { return !m_endpointUrl.empty(); }

    void executeParams(const std::string& sql, const std::vector<SqlValue>& params) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        (void)execHttp(sql, params);
    }

    void queryParams(
        const std::string& sql,
        const std::vector<SqlValue>& params,
        std::function<void(const SqlRow&)> rowCallback
    ) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto root = execHttp(sql, params);
        auto rowsIt = root.objVal.find("rows");
        if (rowsIt == root.objVal.end() || rowsIt->second.type != neon_detail::JVal::Type::Array) {
            return;
        }
        for (const auto& rowVal : rowsIt->second.arrVal) {
            if (rowVal.type != neon_detail::JVal::Type::Object) continue;
            SqlRow row;
            for (const auto& kv : rowVal.objVal) {
                row[kv.first] = kv.second.toCellString();
            }
            rowCallback(row);
        }
    }
};

inline void registerNeonPostgresDriver() {
    auto factory = [](const std::string& uri) -> std::unique_ptr<ISqlConnection> {
        return std::make_unique<NeonPostgresConnection>(uri);
    };
    SqlDriverRegistry::instance().registerScheme("postgres", factory);
    SqlDriverRegistry::instance().registerScheme("postgresql", factory);
}

} // namespace np

#endif // !NOVACPP_HAS_POSTGRES
