#include "YouTubeService.hpp"
#include "../../novacpp/platform.hpp"
#include "../../novacpp/fetch.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace {

// ============================================================================
// Lightweight, Spec-Compliant Recursive-Descent JSON Parser (C++17)
// Handles nested objects/arrays, escaped chars, and \uXXXX UTF-8 encoding.
// ============================================================================
struct JsonValue {
    enum class Type { Null, Bool, Number, String, Array, Object };
    Type type = Type::Null;
    bool boolVal = false;
    double numVal = 0.0;
    std::string strVal;
    std::vector<JsonValue> arrVal;
    std::map<std::string, JsonValue> objVal;

    bool isObject() const { return type == Type::Object; }
    bool isArray() const { return type == Type::Array; }
    bool isString() const { return type == Type::String; }
    bool isNumber() const { return type == Type::Number; }
    bool isNull() const { return type == Type::Null; }

    static const JsonValue& empty() {
        static const JsonValue kNull;
        return kNull;
    }

    const JsonValue& at(const std::string& key) const {
        if (type != Type::Object) return empty();
        auto it = objVal.find(key);
        return (it != objVal.end()) ? it->second : empty();
    }

    std::string getString(const std::string& key, const std::string& fallback = "") const {
        const auto& v = at(key);
        if (v.type == Type::String) return v.strVal;
        if (v.type == Type::Number) {
            std::ostringstream oss;
            oss << static_cast<int64_t>(v.numVal);
            return oss.str();
        }
        return fallback;
    }

    int getInt(const std::string& key, int fallback = 0) const {
        const auto& v = at(key);
        if (v.type == Type::Number) return static_cast<int>(v.numVal);
        if (v.type == Type::String) {
            try { return std::stoi(v.strVal); } catch (...) {}
        }
        return fallback;
    }
};

class JsonParser {
    const std::string& s;
    size_t pos = 0;

    void skipWs() {
        while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r' || s[pos] == '\n')) {
            ++pos;
        }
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

    bool parseHex4(uint32_t& out) {
        if (pos + 4 > s.size()) return false;
        out = 0;
        for (int i = 0; i < 4; ++i) {
            char c = s[pos++];
            out <<= 4;
            if (c >= '0' && c <= '9') out |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') out |= static_cast<uint32_t>(10 + c - 'a');
            else if (c >= 'A' && c <= 'F') out |= static_cast<uint32_t>(10 + c - 'A');
            else return false;
        }
        return true;
    }

    std::string parseString() {
        std::string out;
        if (pos >= s.size() || s[pos] != '"') return out;
        ++pos; // skip opening quote
        while (pos < s.size()) {
            char c = s[pos++];
            if (c == '"') break;
            if (c == '\\' && pos < s.size()) {
                char esc = s[pos++];
                switch (esc) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        uint32_t cp = 0;
                        if (parseHex4(cp)) {
                            if (cp >= 0xD800 && cp <= 0xDBFF && pos + 2 <= s.size() && s[pos] == '\\' && s[pos + 1] == 'u') {
                                pos += 2;
                                uint32_t low = 0;
                                if (parseHex4(low) && low >= 0xDC00 && low <= 0xDFFF) {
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

    JsonValue parseNumber() {
        JsonValue v;
        v.type = JsonValue::Type::Number;
        size_t start = pos;
        if (pos < s.size() && s[pos] == '-') ++pos;
        while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) ++pos;
        if (pos < s.size() && s[pos] == '.') {
            ++pos;
            while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) ++pos;
        }
        if (pos < s.size() && (s[pos] == 'e' || s[pos] == 'E')) {
            ++pos;
            if (pos < s.size() && (s[pos] == '+' || s[pos] == '-')) ++pos;
            while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) ++pos;
        }
        try {
            v.numVal = std::stod(s.substr(start, pos - start));
        } catch (...) {
            v.numVal = 0.0;
        }
        return v;
    }

public:
    explicit JsonParser(const std::string& input) : s(input) {}

    JsonValue parseValue() {
        skipWs();
        if (pos >= s.size()) return {};
        char c = s[pos];
        if (c == '"') {
            JsonValue v;
            v.type = JsonValue::Type::String;
            v.strVal = parseString();
            return v;
        }
        if (c == '{') {
            JsonValue v;
            v.type = JsonValue::Type::Object;
            ++pos;
            skipWs();
            if (pos < s.size() && s[pos] == '}') { ++pos; return v; }
            while (pos < s.size()) {
                skipWs();
                if (pos >= s.size() || s[pos] != '"') break;
                std::string key = parseString();
                skipWs();
                if (pos < s.size() && s[pos] == ':') ++pos;
                v.objVal[key] = parseValue();
                skipWs();
                if (pos < s.size() && s[pos] == ',') { ++pos; continue; }
                if (pos < s.size() && s[pos] == '}') { ++pos; break; }
                break;
            }
            return v;
        }
        if (c == '[') {
            JsonValue v;
            v.type = JsonValue::Type::Array;
            ++pos;
            skipWs();
            if (pos < s.size() && s[pos] == ']') { ++pos; return v; }
            while (pos < s.size()) {
                v.arrVal.push_back(parseValue());
                skipWs();
                if (pos < s.size() && s[pos] == ',') { ++pos; continue; }
                if (pos < s.size() && s[pos] == ']') { ++pos; break; }
                break;
            }
            return v;
        }
        if (c == 't' && s.compare(pos, 4, "true") == 0) {
            pos += 4;
            JsonValue v;
            v.type = JsonValue::Type::Bool;
            v.boolVal = true;
            return v;
        }
        if (c == 'f' && s.compare(pos, 5, "false") == 0) {
            pos += 5;
            JsonValue v;
            v.type = JsonValue::Type::Bool;
            v.boolVal = false;
            return v;
        }
        if (c == 'n' && s.compare(pos, 4, "null") == 0) {
            pos += 4;
            return {};
        }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
            return parseNumber();
        }
        return {};
    }
};

JsonValue parseJson(const std::string& text) {
    JsonParser parser(text);
    return parser.parseValue();
}

// ============================================================================
// Thread-Safe TTL In-Memory Cache (preserves YouTube Data API quota)
// ============================================================================
struct CacheEntryVideos {
    std::vector<VideoItem> items;
    std::string nextPageToken;
    std::time_t expiresAt = 0;
};
struct CacheEntryComments {
    std::vector<CommentItem> items;
    std::time_t expiresAt = 0;
};
struct ChannelInfo {
    std::string avatar;
    std::string subscriberCountRaw;
    std::string subscriberCountText;
    std::time_t expiresAt = 0;
};

static std::mutex g_cacheMtx;
static std::unordered_map<std::string, CacheEntryVideos> g_videoListCache;
static std::unordered_map<std::string, std::pair<VideoItem, std::time_t>> g_videoCache;
static std::unordered_map<std::string, CacheEntryComments> g_commentsCache;
static std::unordered_map<std::string, ChannelInfo> g_channelCache;

constexpr int kListCacheTtlSec = 300;     // 5 min
constexpr int kVideoCacheTtlSec = 600;    // 10 min
constexpr int kChannelCacheTtlSec = 1800; // 30 min

static std::string bestThumbnail(const JsonValue& thumbs) {
    if (thumbs.at("maxres").isObject()) {
        std::string u = thumbs.at("maxres").getString("url");
        if (!u.empty()) return u;
    }
    if (thumbs.at("standard").isObject()) {
        std::string u = thumbs.at("standard").getString("url");
        if (!u.empty()) return u;
    }
    if (thumbs.at("high").isObject()) {
        std::string u = thumbs.at("high").getString("url");
        if (!u.empty()) return u;
    }
    if (thumbs.at("medium").isObject()) {
        std::string u = thumbs.at("medium").getString("url");
        if (!u.empty()) return u;
    }
    return thumbs.at("default").getString("url");
}

static std::string mediumThumbnail(const JsonValue& thumbs) {
    if (thumbs.at("high").isObject()) {
        std::string u = thumbs.at("high").getString("url");
        if (!u.empty()) return u;
    }
    if (thumbs.at("medium").isObject()) {
        std::string u = thumbs.at("medium").getString("url");
        if (!u.empty()) return u;
    }
    return thumbs.at("default").getString("url");
}

static VideoItem parseVideoObject(const JsonValue& item, bool isSearchItem = false) {
    VideoItem v;
    if (isSearchItem) {
        const auto& idObj = item.at("id");
        v.id = idObj.isObject() ? idObj.getString("videoId") : item.getString("id");
    } else {
        v.id = item.getString("id");
    }

    const auto& snippet = item.at("snippet");
    v.title = snippet.getString("title");
    v.description = snippet.getString("description");
    v.channelId = snippet.getString("channelId");
    v.channelTitle = snippet.getString("channelTitle");
    v.publishedAt = snippet.getString("publishedAt");
    v.timeAgo = YouTubeService::formatTimeAgo(v.publishedAt);
    v.categoryId = snippet.getString("categoryId");
    std::string liveStatus = snippet.getString("liveBroadcastContent");
    v.isLive = (liveStatus == "live");

    const auto& thumbs = snippet.at("thumbnails");
    v.thumbnail = mediumThumbnail(thumbs);
    v.thumbnailHigh = bestThumbnail(thumbs);
    if (v.thumbnail.empty() && !v.id.empty()) {
        v.thumbnail = "https://i.ytimg.com/vi/" + v.id + "/hqdefault.jpg";
    }
    if (v.thumbnailHigh.empty()) v.thumbnailHigh = v.thumbnail;

    const auto& contentDetails = item.at("contentDetails");
    std::string isoDur = contentDetails.getString("duration");
    if (!isoDur.empty() || v.isLive) {
        v.duration = YouTubeService::formatDuration(isoDur, v.isLive);
    }

    const auto& stats = item.at("statistics");
    if (stats.isObject()) {
        v.viewCountRaw = stats.getString("viewCount", "0");
        v.viewCountText = YouTubeService::formatViewCount(v.viewCountRaw, v.isLive);
        v.likeCountRaw = stats.getString("likeCount", "0");
        v.likeCountText = YouTubeService::formatLikeCount(v.likeCountRaw);
        v.commentCountText = stats.getString("commentCount", "0");
    } else {
        v.viewCountText = v.isLive ? "Live now" : "";
    }

    return v;
}

static void enrichWithChannels(std::vector<VideoItem>& videos) {
    if (videos.empty()) return;
    std::string apiKey = YouTubeService::getApiKey();
    if (apiKey.empty()) return;

    std::time_t now = std::time(nullptr);
    std::vector<std::string> missingIds;
    std::unordered_set<std::string> seen;

    {
        std::lock_guard<std::mutex> lock(g_cacheMtx);
        for (auto& v : videos) {
            if (v.channelId.empty()) continue;
            auto it = g_channelCache.find(v.channelId);
            if (it != g_channelCache.end() && it->second.expiresAt > now) {
                v.channelAvatar = it->second.avatar;
                v.subscriberCountText = it->second.subscriberCountText;
            } else if (seen.insert(v.channelId).second) {
                missingIds.push_back(v.channelId);
            }
        }
    }

    if (!missingIds.empty()) {
        // Batch up to 50 channel IDs per call
        std::string idsParam;
        for (size_t i = 0; i < missingIds.size() && i < 50; ++i) {
            if (i > 0) idsParam += ",";
            idsParam += missingIds[i];
        }
        std::string url = "https://www.googleapis.com/youtube/v3/channels?part=snippet,statistics&id="
                        + YouTubeService::urlEncode(idsParam) + "&key=" + apiKey;
        auto res = np::get(url);
        if (res.ok()) {
            JsonValue root = parseJson(res.body);
            const auto& items = root.at("items");
            if (items.isArray()) {
                std::lock_guard<std::mutex> lock(g_cacheMtx);
                for (const auto& ch : items.arrVal) {
                    std::string cid = ch.getString("id");
                    if (cid.empty()) continue;
                    ChannelInfo info;
                    info.avatar = ch.at("snippet").at("thumbnails").at("default").getString("url");
                    info.subscriberCountRaw = ch.at("statistics").getString("subscriberCount", "");
                    info.subscriberCountText = YouTubeService::formatSubscriberCount(info.subscriberCountRaw);
                    info.expiresAt = now + kChannelCacheTtlSec;
                    g_channelCache[cid] = info;
                }
            }
        }
    }

    // Apply populated cache
    std::lock_guard<std::mutex> lock(g_cacheMtx);
    for (auto& v : videos) {
        auto it = g_channelCache.find(v.channelId);
        if (it != g_channelCache.end()) {
            v.channelAvatar = it->second.avatar;
            v.subscriberCountText = it->second.subscriberCountText;
        }
    }
}

static std::vector<VideoItem> fetchVideosByIds(const std::vector<std::string>& ids) {
    std::vector<VideoItem> result;
    if (ids.empty()) return result;
    std::string apiKey = YouTubeService::getApiKey();
    if (apiKey.empty()) return result;

    std::string idJoined;
    for (size_t i = 0; i < ids.size() && i < 50; ++i) {
        if (i > 0) idJoined += ",";
        idJoined += ids[i];
    }

    std::string url = "https://www.googleapis.com/youtube/v3/videos?part=snippet,contentDetails,statistics&id="
                    + YouTubeService::urlEncode(idJoined) + "&key=" + apiKey;
    auto res = np::get(url);
    if (!res.ok()) return result;

    JsonValue root = parseJson(res.body);
    const auto& items = root.at("items");
    if (!items.isArray()) return result;

    std::unordered_map<std::string, VideoItem> byId;
    for (const auto& item : items.arrVal) {
        VideoItem v = parseVideoObject(item, false);
        if (!v.id.empty()) {
            byId[v.id] = v;
        }
    }

    // Preserve original search ranking order
    for (const auto& id : ids) {
        auto it = byId.find(id);
        if (it != byId.end()) {
            result.push_back(it->second);
        }
    }

    enrichWithChannels(result);
    return result;
}

static int64_t parseIsoTimestamp(const std::string& iso) {
    if (iso.size() < 19) return 0;
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
    if (std::sscanf(iso.c_str(), "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &s) != 6) {
        return 0;
    }
    std::tm tmVal{};
    tmVal.tm_year = y - 1900;
    tmVal.tm_mon = mo - 1;
    tmVal.tm_mday = d;
    tmVal.tm_hour = h;
    tmVal.tm_min = mi;
    tmVal.tm_sec = s;
    tmVal.tm_isdst = 0;
#ifdef _WIN32
    return static_cast<int64_t>(_mkgmtime(&tmVal));
#else
    return static_cast<int64_t>(timegm(&tmVal));
#endif
}

} // namespace

// ============================================================================
// Public YouTubeService Implementation
// ============================================================================

std::string YouTubeService::getApiKey() {
    return np::getEnvOr("YOUTUBE_DATA_API_KEY", "");
}

bool YouTubeService::hasApiKey() {
    return !getApiKey().empty();
}

std::vector<CategoryChip> YouTubeService::getCategories() {
    return {
        {"0", "All"},
        {"10", "Music"},
        {"20", "Gaming"},
        {"28", "Science & Tech"},
        {"25", "News"},
        {"17", "Sports"},
        {"24", "Entertainment"},
        {"23", "Comedy"},
        {"1", "Film & Animation"},
        {"27", "Education"},
        {"22", "People & Blogs"}
    };
}

std::string YouTubeService::urlEncode(const std::string& value) {
    std::ostringstream escaped;
    escaped.fill('0');
    escaped << std::hex << std::uppercase;
    for (unsigned char c : value) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            escaped << static_cast<char>(c);
        } else if (c == ' ') {
            escaped << '+';
        } else {
            escaped << '%' << std::setw(2) << static_cast<int>(c);
        }
    }
    return escaped.str();
}

std::string YouTubeService::formatCompactCount(uint64_t count) {
    char buf[32];
    if (count >= 1000000000ULL) {
        double v = static_cast<double>(count) / 1e9;
        std::snprintf(buf, sizeof(buf), (v >= 10.0) ? "%.0fB" : "%.1fB", v);
        return buf;
    }
    if (count >= 1000000ULL) {
        double v = static_cast<double>(count) / 1e6;
        std::snprintf(buf, sizeof(buf), (v >= 10.0) ? "%.0fM" : "%.1fM", v);
        return buf;
    }
    if (count >= 1000ULL) {
        double v = static_cast<double>(count) / 1e3;
        std::snprintf(buf, sizeof(buf), (v >= 10.0) ? "%.0fK" : "%.1fK", v);
        return buf;
    }
    return std::to_string(count);
}

std::string YouTubeService::formatViewCount(const std::string& rawCount, bool isLive) {
    if (isLive) {
        if (rawCount.empty() || rawCount == "0") return "Live now";
        try {
            return formatCompactCount(std::stoull(rawCount)) + " watching";
        } catch (...) {
            return "Live now";
        }
    }
    if (rawCount.empty()) return "0 views";
    try {
        uint64_t c = std::stoull(rawCount);
        if (c == 1) return "1 view";
        return formatCompactCount(c) + " views";
    } catch (...) {
        return rawCount + " views";
    }
}

std::string YouTubeService::formatLikeCount(const std::string& rawCount) {
    if (rawCount.empty() || rawCount == "0") return "Like";
    try {
        return formatCompactCount(std::stoull(rawCount));
    } catch (...) {
        return rawCount;
    }
}

std::string YouTubeService::formatSubscriberCount(const std::string& rawCount) {
    if (rawCount.empty()) return "";
    try {
        uint64_t c = std::stoull(rawCount);
        if (c == 0) return "";
        return formatCompactCount(c) + " subscribers";
    } catch (...) {
        return "";
    }
}

std::string YouTubeService::formatDuration(const std::string& iso8601, bool isLive) {
    if (isLive) return "LIVE";
    if (iso8601.empty() || iso8601[0] != 'P') return "";

    int hours = 0, minutes = 0, seconds = 0;
    int current = 0;
    bool inTime = false;
    for (char c : iso8601) {
        if (c == 'T') {
            inTime = true;
            current = 0;
        } else if (std::isdigit(static_cast<unsigned char>(c))) {
            current = current * 10 + (c - '0');
        } else if (inTime) {
            if (c == 'H') hours = current;
            else if (c == 'M') minutes = current;
            else if (c == 'S') seconds = current;
            current = 0;
        } else if (c == 'D') {
            hours += current * 24;
            current = 0;
        }
    }

    char buf[32];
    if (hours > 0) {
        std::snprintf(buf, sizeof(buf), "%d:%02d:%02d", hours, minutes, seconds);
    } else {
        std::snprintf(buf, sizeof(buf), "%d:%02d", minutes, seconds);
    }
    return buf;
}

std::string YouTubeService::formatTimeAgo(const std::string& isoDate) {
    int64_t ts = parseIsoTimestamp(isoDate);
    if (ts <= 0) return "";
    int64_t now = static_cast<int64_t>(std::time(nullptr));
    int64_t diff = now - ts;
    if (diff < 60) return "Just now";
    if (diff < 3600) {
        int64_t m = diff / 60;
        return std::to_string(m) + (m == 1 ? " minute ago" : " minutes ago");
    }
    if (diff < 86400) {
        int64_t h = diff / 3600;
        return std::to_string(h) + (h == 1 ? " hour ago" : " hours ago");
    }
    if (diff < 604800) {
        int64_t d = diff / 86400;
        return std::to_string(d) + (d == 1 ? " day ago" : " days ago");
    }
    if (diff < 2592000) {
        int64_t w = diff / 604800;
        return std::to_string(w) + (w == 1 ? " week ago" : " weeks ago");
    }
    if (diff < 31536000) {
        int64_t mo = diff / 2592000;
        return std::to_string(mo) + (mo == 1 ? " month ago" : " months ago");
    }
    int64_t y = diff / 31536000;
    return std::to_string(y) + (y == 1 ? " year ago" : " years ago");
}

std::string YouTubeService::formatUploadDate(const std::string& isoDate) {
    static const char* kMonths[] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };
    int y = 0, mo = 0, d = 0;
    if (std::sscanf(isoDate.c_str(), "%d-%d-%d", &y, &mo, &d) == 3 && mo >= 1 && mo <= 12) {
        return std::string(kMonths[mo - 1]) + " " + std::to_string(d) + ", " + std::to_string(y);
    }
    return isoDate.substr(0, std::min<size_t>(10, isoDate.size()));
}

std::string YouTubeService::channelInitialColor(const std::string& name) {
    static const char* kColors[] = {
        "#cc0000", "#1a73e8", "#0d904f", "#e37400", "#9334e6",
        "#d93025", "#007b83", "#c2185b", "#3949ab", "#00897b"
    };
    size_t h = 0;
    for (unsigned char c : name) h = h * 31 + c;
    return kColors[h % 10];
}

VideoPage YouTubeService::getTrendingVideosPage(const std::string& categoryId, int maxResults, const std::string& pageToken) {
    std::string key = "trending_" + categoryId + "_" + std::to_string(maxResults) + "_" + pageToken;
    std::time_t now = std::time(nullptr);
    {
        std::lock_guard<std::mutex> lock(g_cacheMtx);
        auto it = g_videoListCache.find(key);
        if (it != g_videoListCache.end() && it->second.expiresAt > now && !it->second.items.empty()) {
            return {it->second.items, it->second.nextPageToken};
        }
    }

    std::string apiKey = getApiKey();
    if (apiKey.empty()) return {};

    std::string url = "https://www.googleapis.com/youtube/v3/videos?part=snippet,contentDetails,statistics"
                      "&chart=mostPopular&regionCode=US&maxResults=" + std::to_string(maxResults);
    if (!categoryId.empty() && categoryId != "0") {
        url += "&videoCategoryId=" + urlEncode(categoryId);
    }
    if (!pageToken.empty()) {
        url += "&pageToken=" + urlEncode(pageToken);
    }
    url += "&key=" + apiKey;

    auto res = np::get(url);
    if (!res.ok()) {
        std::cerr << "[YouTubeService] Trending API error HTTP " << res.status << ": " << res.body.substr(0, 200) << "\n";
        return {};
    }

    JsonValue root = parseJson(res.body);
    std::string nextToken = root.getString("nextPageToken");
    const auto& items = root.at("items");
    std::vector<VideoItem> videos;
    if (items.isArray()) {
        videos.reserve(items.arrVal.size());
        for (const auto& item : items.arrVal) {
            VideoItem v = parseVideoObject(item, false);
            if (!v.id.empty()) {
                videos.push_back(std::move(v));
            }
        }
    }

    enrichWithChannels(videos);

    if (!videos.empty()) {
        std::lock_guard<std::mutex> lock(g_cacheMtx);
        g_videoListCache[key] = {videos, nextToken, now + kListCacheTtlSec};
        for (const auto& v : videos) {
            g_videoCache[v.id] = {v, now + kVideoCacheTtlSec};
        }
    }
    return {videos, nextToken};
}

std::vector<VideoItem> YouTubeService::getTrendingVideos(const std::string& categoryId, int maxResults) {
    return getTrendingVideosPage(categoryId, maxResults, "").items;
}

VideoPage YouTubeService::searchVideosPage(const std::string& query, int maxResults, const std::string& pageToken) {
    if (query.empty()) return getTrendingVideosPage("0", maxResults, pageToken);

    std::string key = "search_" + query + "_" + std::to_string(maxResults) + "_" + pageToken;
    std::time_t now = std::time(nullptr);
    {
        std::lock_guard<std::mutex> lock(g_cacheMtx);
        auto it = g_videoListCache.find(key);
        if (it != g_videoListCache.end() && it->second.expiresAt > now && !it->second.items.empty()) {
            return {it->second.items, it->second.nextPageToken};
        }
    }

    std::string apiKey = getApiKey();
    if (apiKey.empty()) return {};

    std::string url = "https://www.googleapis.com/youtube/v3/search?part=snippet&type=video&maxResults="
                    + std::to_string(maxResults) + "&q=" + urlEncode(query);
    if (!pageToken.empty()) {
        url += "&pageToken=" + urlEncode(pageToken);
    }
    url += "&key=" + apiKey;

    auto res = np::get(url);
    if (!res.ok()) {
        std::cerr << "[YouTubeService] Search API error HTTP " << res.status << ": " << res.body.substr(0, 200) << "\n";
        return {};
    }

    JsonValue root = parseJson(res.body);
    std::string nextToken = root.getString("nextPageToken");
    const auto& items = root.at("items");
    std::vector<std::string> ids;
    std::vector<VideoItem> fallbackList;
    if (items.isArray()) {
        for (const auto& item : items.arrVal) {
            VideoItem v = parseVideoObject(item, true);
            if (!v.id.empty()) {
                ids.push_back(v.id);
                fallbackList.push_back(std::move(v));
            }
        }
    }

    std::vector<VideoItem> videos = fetchVideosByIds(ids);
    if (videos.empty()) videos = std::move(fallbackList);

    if (!videos.empty()) {
        std::lock_guard<std::mutex> lock(g_cacheMtx);
        g_videoListCache[key] = {videos, nextToken, now + kListCacheTtlSec};
        for (const auto& v : videos) {
            g_videoCache[v.id] = {v, now + kVideoCacheTtlSec};
        }
    }
    return {videos, nextToken};
}

std::vector<VideoItem> YouTubeService::searchVideos(const std::string& query, int maxResults) {
    return searchVideosPage(query, maxResults, "").items;
}

VideoItem YouTubeService::getVideoDetails(const std::string& videoId) {
    if (videoId.empty()) return {};
    std::time_t now = std::time(nullptr);
    {
        std::lock_guard<std::mutex> lock(g_cacheMtx);
        auto it = g_videoCache.find(videoId);
        if (it != g_videoCache.end() && it->second.second > now && !it->second.first.title.empty()) {
            return it->second.first;
        }
    }

    auto list = fetchVideosByIds({videoId});
    if (!list.empty()) {
        std::lock_guard<std::mutex> lock(g_cacheMtx);
        g_videoCache[videoId] = {list[0], now + kVideoCacheTtlSec};
        return list[0];
    }
    return {};
}

std::vector<VideoItem> YouTubeService::getRelatedVideos(const VideoItem& currentVideo, int maxResults) {
    // Use first few words of the title as a natural YouTube-style related query
    std::istringstream iss(currentVideo.title);
    std::string word, query;
    int count = 0;
    while (iss >> word && count < 4) {
        if (word.size() >= 3) {
            if (!query.empty()) query += " ";
            query += word;
            ++count;
        }
    }
    if (query.empty()) query = currentVideo.channelTitle;

    auto results = searchVideos(query, maxResults + 2);
    std::vector<VideoItem> filtered;
    for (auto& v : results) {
        if (v.id != currentVideo.id) {
            filtered.push_back(std::move(v));
        }
        if (static_cast<int>(filtered.size()) >= maxResults) break;
    }
    if (filtered.size() < 6) {
        auto trending = getTrendingVideos(currentVideo.categoryId.empty() ? "0" : currentVideo.categoryId, maxResults);
        for (auto& v : trending) {
            if (v.id != currentVideo.id) filtered.push_back(std::move(v));
            if (static_cast<int>(filtered.size()) >= maxResults) break;
        }
    }
    return filtered;
}

std::vector<VideoItem> YouTubeService::getShortsVideos(int maxResults) {
    std::string key = "shorts_" + std::to_string(maxResults);
    std::time_t now = std::time(nullptr);
    {
        std::lock_guard<std::mutex> lock(g_cacheMtx);
        auto it = g_videoListCache.find(key);
        if (it != g_videoListCache.end() && it->second.expiresAt > now && !it->second.items.empty()) {
            return it->second.items;
        }
    }

    auto videos = searchVideos("#shorts", maxResults);
    for (auto& v : videos) v.isShort = true;
    if (!videos.empty()) {
        std::lock_guard<std::mutex> lock(g_cacheMtx);
        g_videoListCache[key] = {videos, "", now + kListCacheTtlSec};
    }
    return videos;
}

std::vector<CommentItem> YouTubeService::getVideoComments(const std::string& videoId, int maxResults) {
    if (videoId.empty()) return {};
    std::time_t now = std::time(nullptr);
    {
        std::lock_guard<std::mutex> lock(g_cacheMtx);
        auto it = g_commentsCache.find(videoId);
        if (it != g_commentsCache.end() && it->second.expiresAt > now) {
            return it->second.items;
        }
    }

    std::string apiKey = getApiKey();
    if (apiKey.empty()) return {};

    std::string url = "https://www.googleapis.com/youtube/v3/commentThreads?part=snippet&videoId="
                    + urlEncode(videoId) + "&maxResults=" + std::to_string(maxResults)
                    + "&order=relevance&textFormat=plainText&key=" + apiKey;

    auto res = np::get(url);
    if (!res.ok()) {
        return {};
    }

    JsonValue root = parseJson(res.body);
    const auto& items = root.at("items");
    std::vector<CommentItem> comments;
    if (items.isArray()) {
        for (const auto& item : items.arrVal) {
            const auto& top = item.at("snippet").at("topLevelComment");
            const auto& cs = top.at("snippet");
            CommentItem c;
            c.id = top.getString("id");
            c.authorName = cs.getString("authorDisplayName", "YouTube User");
            c.authorAvatar = cs.getString("authorProfileImageUrl");
            c.text = cs.getString("textDisplay");
            c.publishedAt = cs.getString("publishedAt");
            c.timeAgo = formatTimeAgo(c.publishedAt);
            int likes = cs.getInt("likeCount", 0);
            c.likeCountText = (likes > 0) ? formatCompactCount(static_cast<uint64_t>(likes)) : "";
            c.replyCount = item.at("snippet").getInt("totalReplyCount", 0);
            comments.push_back(std::move(c));
        }
    }

    std::lock_guard<std::mutex> lock(g_cacheMtx);
    g_commentsCache[videoId] = {comments, now + kListCacheTtlSec};
    return comments;
}
