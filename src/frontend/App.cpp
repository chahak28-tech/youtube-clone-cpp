#include <string>
#include <vector>
#include <map>
#include <ctime>
#include <sstream>
#include <algorithm>
#include <iostream>

#include "../../novacpp/html.hpp"
#include "../../novacpp/state.hpp"
#include "../../novacpp/fetch.hpp"
#include "../backend/Database.hpp"
#include "../backend/YouTubeService.hpp"

// ============================================================================
// SESSION-ISOLATED REACTIVE STATE (np::State<T>)
// ============================================================================
static np::State<std::string> g_viewMode("home");        // home | search | watch | shorts | history | liked | watch_later | subscriptions | trending
static np::State<std::string> g_activeCategory("0");     // YouTube videoCategoryId ("0" = All)
static np::State<std::string> g_searchQuery("");
static np::State<std::string> g_activeVideoId("");
static np::State<int> g_shortIndex(0);
static np::State<int> g_sidebarOpen(1);
static np::State<int> g_descExpanded(0);

// ============================================================================
// SQLITE PERSISTENCE HELPERS (Parameterized Queries Only)
// ============================================================================
namespace db_yt {

static bool isVideoLiked(const std::string& videoId) {
    if (videoId.empty()) return false;
    try {
        return !Database::query("SELECT video_id FROM liked_videos WHERE video_id = ? LIMIT 1;", videoId).empty();
    } catch (...) { return false; }
}

static bool isVideoSaved(const std::string& videoId) {
    if (videoId.empty()) return false;
    try {
        return !Database::query("SELECT video_id FROM watch_later WHERE video_id = ? LIMIT 1;", videoId).empty();
    } catch (...) { return false; }
}

static bool isSubscribed(const std::string& channelId) {
    if (channelId.empty()) return false;
    try {
        return !Database::query("SELECT channel_id FROM subscriptions WHERE channel_id = ? LIMIT 1;", channelId).empty();
    } catch (...) { return false; }
}

static void recordHistory(const VideoItem& v) {
    if (v.id.empty()) return;
    try {
        int64_t now = static_cast<int64_t>(std::time(nullptr));
        Database::execute(
            "INSERT INTO watch_history "
            "(video_id, title, channel_title, channel_id, thumbnail, duration, views_text, channel_avatar, watched_at) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?) "
            "ON CONFLICT (video_id) DO UPDATE SET "
            "title = EXCLUDED.title, channel_title = EXCLUDED.channel_title, channel_id = EXCLUDED.channel_id, "
            "thumbnail = EXCLUDED.thumbnail, duration = EXCLUDED.duration, views_text = EXCLUDED.views_text, "
            "channel_avatar = EXCLUDED.channel_avatar, watched_at = EXCLUDED.watched_at;",
            v.id, v.title, v.channelTitle, v.channelId, v.thumbnail, v.duration, v.viewCountText, v.channelAvatar, now
        );
    } catch (...) {}
}

static void toggleLike(const VideoItem& v) {
    if (v.id.empty()) return;
    try {
        if (isVideoLiked(v.id)) {
            Database::execute("DELETE FROM liked_videos WHERE video_id = ?;", v.id);
        } else {
            int64_t now = static_cast<int64_t>(std::time(nullptr));
            Database::execute(
                "INSERT INTO liked_videos "
                "(video_id, title, channel_title, channel_id, thumbnail, duration, views_text, channel_avatar, liked_at) "
                "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?) "
                "ON CONFLICT (video_id) DO UPDATE SET "
                "title = EXCLUDED.title, channel_title = EXCLUDED.channel_title, channel_id = EXCLUDED.channel_id, "
                "thumbnail = EXCLUDED.thumbnail, duration = EXCLUDED.duration, views_text = EXCLUDED.views_text, "
                "channel_avatar = EXCLUDED.channel_avatar, liked_at = EXCLUDED.liked_at;",
                v.id, v.title, v.channelTitle, v.channelId, v.thumbnail, v.duration, v.viewCountText, v.channelAvatar, now
            );
        }
    } catch (...) {}
}

static void toggleSave(const VideoItem& v) {
    if (v.id.empty()) return;
    try {
        if (isVideoSaved(v.id)) {
            Database::execute("DELETE FROM watch_later WHERE video_id = ?;", v.id);
        } else {
            int64_t now = static_cast<int64_t>(std::time(nullptr));
            Database::execute(
                "INSERT INTO watch_later "
                "(video_id, title, channel_title, channel_id, thumbnail, duration, views_text, channel_avatar, added_at) "
                "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?) "
                "ON CONFLICT (video_id) DO UPDATE SET "
                "title = EXCLUDED.title, channel_title = EXCLUDED.channel_title, channel_id = EXCLUDED.channel_id, "
                "thumbnail = EXCLUDED.thumbnail, duration = EXCLUDED.duration, views_text = EXCLUDED.views_text, "
                "channel_avatar = EXCLUDED.channel_avatar, added_at = EXCLUDED.added_at;",
                v.id, v.title, v.channelTitle, v.channelId, v.thumbnail, v.duration, v.viewCountText, v.channelAvatar, now
            );
        }
    } catch (...) {}
}

static void toggleSubscribe(const VideoItem& v) {
    if (v.channelId.empty()) return;
    try {
        if (isSubscribed(v.channelId)) {
            Database::execute("DELETE FROM subscriptions WHERE channel_id = ?;", v.channelId);
        } else {
            int64_t now = static_cast<int64_t>(std::time(nullptr));
            Database::execute(
                "INSERT INTO subscriptions "
                "(channel_id, channel_title, avatar, subscriber_text, subscribed_at) "
                "VALUES (?, ?, ?, ?, ?) "
                "ON CONFLICT (channel_id) DO UPDATE SET "
                "channel_title = EXCLUDED.channel_title, avatar = EXCLUDED.avatar, "
                "subscriber_text = EXCLUDED.subscriber_text, subscribed_at = EXCLUDED.subscribed_at;",
                v.channelId, v.channelTitle, v.channelAvatar, v.subscriberCountText, now
            );
        }
    } catch (...) {}
}

static void addComment(const std::string& videoId, const std::string& author, const std::string& text) {
    if (videoId.empty() || text.empty()) return;
    try {
        int64_t now = static_cast<int64_t>(std::time(nullptr));
        Database::execute(
            "INSERT INTO user_comments (video_id, author, text, likes, created_at) VALUES (?, ?, ?, 0, ?);",
            videoId, author.empty() ? "You" : author, text, now
        );
    } catch (...) {}
}

static std::vector<CommentItem> getLocalComments(const std::string& videoId) {
    std::vector<CommentItem> out;
    if (videoId.empty()) return out;
    try {
        auto rows = Database::query(
            "SELECT id, author, text, likes, created_at FROM user_comments WHERE video_id = ? ORDER BY created_at DESC;",
            videoId
        );
        for (const auto& r : rows) {
            CommentItem c;
            c.id = "local_" + (r.count("id") ? r.at("id") : "0");
            c.authorName = r.count("author") ? r.at("author") : "You";
            c.text = r.count("text") ? r.at("text") : "";
            int likes = 0;
            try { likes = std::stoi(r.count("likes") ? r.at("likes") : "0"); } catch (...) {}
            c.likeCountText = likes > 0 ? std::to_string(likes) : "";
            c.timeAgo = "Just now";
            c.isLocalUser = true;
            out.push_back(std::move(c));
        }
    } catch (...) {}
    return out;
}

static std::vector<VideoItem> queryVideoTable(const std::string& table, const std::string& orderCol) {
    std::vector<VideoItem> out;
    try {
        auto rows = Database::query(
            "SELECT video_id, title, channel_title, channel_id, thumbnail, duration, views_text, channel_avatar "
            "FROM " + table + " ORDER BY " + orderCol + " DESC LIMIT 50;"
        );
        for (const auto& r : rows) {
            VideoItem v;
            v.id = r.count("video_id") ? r.at("video_id") : "";
            v.title = r.count("title") ? r.at("title") : "";
            v.channelTitle = r.count("channel_title") ? r.at("channel_title") : "";
            v.channelId = r.count("channel_id") ? r.at("channel_id") : "";
            v.thumbnail = r.count("thumbnail") ? r.at("thumbnail") : "";
            v.duration = r.count("duration") ? r.at("duration") : "";
            v.viewCountText = r.count("views_text") ? r.at("views_text") : "";
            v.channelAvatar = r.count("channel_avatar") ? r.at("channel_avatar") : "";
            v.isLive = (v.duration == "LIVE");
            out.push_back(std::move(v));
        }
    } catch (...) {}
    return out;
}

static std::vector<std::map<std::string, std::string>> getSubscriptions() {
    try {
        return Database::query(
            "SELECT channel_id, channel_title, avatar, subscriber_text FROM subscriptions ORDER BY subscribed_at DESC LIMIT 30;"
        );
    } catch (...) { return {}; }
}

} // namespace db_yt

// ============================================================================
// UI ICON & MARKUP HELPERS
// ============================================================================
namespace ui_yt {

static std::string escapeAttrJs(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '\'': out += "\\'"; break;
            case '"': out += "&quot;"; break;
            case '\n': case '\r': out += " "; break;
            default: out += c; break;
        }
    }
    return out;
}

static std::string formatDescriptionHtml(const std::string& desc) {
    std::string escaped = np::escapeHtml(desc);
    // Replace newlines with <br>
    std::string out;
    out.reserve(escaped.size() + 64);
    for (size_t i = 0; i < escaped.size(); ++i) {
        if (escaped[i] == '\n') {
            out += "<br>";
        } else if (escaped[i] == '\r') {
            continue;
        } else {
            out += escaped[i];
        }
    }
    return out;
}

static std::string avatarHtml(const std::string& avatarUrl, const std::string& name, const std::string& cls = "yt-avatar") {
    if (!avatarUrl.empty()) {
        return "<img src=\"" + np::escapeHtml(avatarUrl) + "\" alt=\"" + np::escapeHtml(name)
             + "\" class=\"" + cls + "\" loading=\"lazy\" referrerpolicy=\"no-referrer\" "
               "onerror=\"this.style.display='none';if(this.nextElementSibling)this.nextElementSibling.style.display='flex';\">"
               "<span class=\"" + cls + " yt-avatar-fallback\" style=\"display:none;background:"
             + YouTubeService::channelInitialColor(name) + ";\">"
             + (name.empty() ? "Y" : np::escapeHtml(std::string(1, static_cast<char>(std::toupper(static_cast<unsigned char>(name[0]))))))
             + "</span>";
    }
    std::string initial = name.empty() ? "Y" : std::string(1, static_cast<char>(std::toupper(static_cast<unsigned char>(name[0]))));
    return "<span class=\"" + cls + " yt-avatar-fallback\" style=\"background:"
         + YouTubeService::channelInitialColor(name) + ";\">"
         + np::escapeHtml(initial) + "</span>";
}

static const char* kVerifiedSvg =
    "<svg class=\"yt-verified\" viewBox=\"0 0 24 24\" width=\"14\" height=\"14\" fill=\"currentColor\">"
    "<path d=\"M12 2C6.5 2 2 6.5 2 12s4.5 10 10 10 10-4.5 10-10S17.5 2 12 2zm-1.9 14.7L6 12.6l1.5-1.5 2.6 2.6 6.4-6.4 1.5 1.5-7.9 7.9z\"/>"
    "</svg>";

static std::string videoCardHtml(const VideoItem& v) {
    std::string jsId = escapeAttrJs(v.id);
    std::string badgeClass = v.isLive ? "yt-duration yt-live-badge" : "yt-duration";
    std::string badgeHtml = v.duration.empty() ? "" : "<span class=\"" + badgeClass + "\">" + np::escapeHtml(v.duration) + "</span>";
    std::string metaLine;
    if (!v.viewCountText.empty() && !v.timeAgo.empty()) {
        metaLine = np::escapeHtml(v.viewCountText) + " &bull; " + np::escapeHtml(v.timeAgo);
    } else if (!v.viewCountText.empty()) {
        metaLine = np::escapeHtml(v.viewCountText);
    } else {
        metaLine = np::escapeHtml(v.timeAgo);
    }

    std::string html;
    html += "<article class=\"yt-video-card\" data-video-id=\"" + np::escapeHtml(v.id) + "\" onclick=\"window.ytWatch('" + jsId + "')\">";
    html += "  <div class=\"yt-thumb-wrap\">";
    html += "    <img src=\"" + np::escapeHtml(v.thumbnail) + "\" alt=\"" + np::escapeHtml(v.title)
          + "\" class=\"yt-thumb\" loading=\"lazy\" referrerpolicy=\"no-referrer\">";
    html += badgeHtml;
    html += "    <div class=\"yt-thumb-hover-actions\" onclick=\"event.stopPropagation();\">";
    html += "      <button type=\"button\" class=\"yt-hover-btn\" title=\"Watch later\" onclick=\"window.ytQuickSave('" + jsId + "')\">";
    html += "        <svg viewBox=\"0 0 24 24\" width=\"18\" height=\"18\" fill=\"currentColor\"><path d=\"M12 2C6.48 2 2 6.48 2 12s4.48 10 10 10 10-4.48 10-10S17.52 2 12 2zm0 18c-4.41 0-8-3.59-8-8s3.59-8 8-8 8 3.59 8 8-3.59 8-8 8zm.5-13H11v6l5.25 3.15.75-1.23-4.5-2.67V7z\"/></svg>";
    html += "      </button>";
    html += "    </div>";
    html += "  </div>";
    html += "  <div class=\"yt-card-info\">";
    html += "    <div class=\"yt-card-avatar\">" + avatarHtml(v.channelAvatar, v.channelTitle, "yt-avatar") + "</div>";
    html += "    <div class=\"yt-card-meta\">";
    html += "      <h3 class=\"yt-card-title\" title=\"" + np::escapeHtml(v.title) + "\">" + np::escapeHtml(v.title) + "</h3>";
    html += "      <div class=\"yt-card-channel\" onclick=\"event.stopPropagation();window.ytSearch('" + escapeAttrJs(v.channelTitle) + "')\">";
    html += "        <span>" + np::escapeHtml(v.channelTitle) + "</span>" + std::string(kVerifiedSvg);
    html += "      </div>";
    html += "      <div class=\"yt-card-stats\">" + metaLine + "</div>";
    html += "    </div>";
    html += "    <button type=\"button\" class=\"yt-card-menu\" aria-label=\"More actions\" onclick=\"event.stopPropagation();window.ytShare('" + jsId + "')\" title=\"Share video\">";
    html += "      <svg viewBox=\"0 0 24 24\" width=\"20\" height=\"20\" fill=\"currentColor\"><path d=\"M12 8c1.1 0 2-.9 2-2s-.9-2-2-2-2 .9-2 2 .9 2 2 2zm0 2c-1.1 0-2 .9-2 2s.9 2 2 2 2-.9 2-2-.9-2-2-2zm0 6c-1.1 0-2 .9-2 2s.9 2 2 2 2-.9 2-2-.9-2-2-2z\"/></svg>";
    html += "    </button>";
    html += "  </div>";
    html += "</article>";
    return html;
}

static std::string searchRowCardHtml(const VideoItem& v) {
    std::string jsId = escapeAttrJs(v.id);
    std::string badgeClass = v.isLive ? "yt-duration yt-live-badge" : "yt-duration";
    std::string badgeHtml = v.duration.empty() ? "" : "<span class=\"" + badgeClass + "\">" + np::escapeHtml(v.duration) + "</span>";
    std::string metaLine;
    if (!v.viewCountText.empty() && !v.timeAgo.empty()) {
        metaLine = np::escapeHtml(v.viewCountText) + " &bull; " + np::escapeHtml(v.timeAgo);
    } else if (!v.viewCountText.empty()) {
        metaLine = np::escapeHtml(v.viewCountText);
    } else {
        metaLine = np::escapeHtml(v.timeAgo);
    }
    std::string snippet = v.description;
    if (snippet.size() > 160) snippet = snippet.substr(0, 157) + "...";

    std::string html;
    html += "<article class=\"yt-search-card\" data-video-id=\"" + np::escapeHtml(v.id) + "\" onclick=\"window.ytWatch('" + jsId + "')\">";
    html += "  <div class=\"yt-search-thumb-wrap\">";
    html += "    <img src=\"" + np::escapeHtml(v.thumbnail) + "\" alt=\"" + np::escapeHtml(v.title)
          + "\" class=\"yt-thumb\" loading=\"lazy\" referrerpolicy=\"no-referrer\">";
    html += badgeHtml;
    html += "  </div>";
    html += "  <div class=\"yt-search-meta\">";
    html += "    <h3 class=\"yt-search-title\">" + np::escapeHtml(v.title) + "</h3>";
    html += "    <div class=\"yt-search-stats\">" + metaLine + "</div>";
    html += "    <div class=\"yt-search-channel\" onclick=\"event.stopPropagation();window.ytSearch('" + escapeAttrJs(v.channelTitle) + "')\">";
    html += avatarHtml(v.channelAvatar, v.channelTitle, "yt-avatar-sm");
    html += "      <span>" + np::escapeHtml(v.channelTitle) + "</span>" + std::string(kVerifiedSvg);
    html += "    </div>";
    if (!snippet.empty()) {
        html += "    <p class=\"yt-search-desc\">" + np::escapeHtml(snippet) + "</p>";
    }
    html += "  </div>";
    html += "</article>";
    return html;
}

static std::string relatedCardHtml(const VideoItem& v) {
    std::string jsId = escapeAttrJs(v.id);
    std::string badgeClass = v.isLive ? "yt-duration yt-duration-sm yt-live-badge" : "yt-duration yt-duration-sm";
    std::string badgeHtml = v.duration.empty() ? "" : "<span class=\"" + badgeClass + "\">" + np::escapeHtml(v.duration) + "</span>";
    std::string metaLine;
    if (!v.viewCountText.empty() && !v.timeAgo.empty()) {
        metaLine = np::escapeHtml(v.viewCountText) + " &bull; " + np::escapeHtml(v.timeAgo);
    } else if (!v.viewCountText.empty()) {
        metaLine = np::escapeHtml(v.viewCountText);
    } else {
        metaLine = np::escapeHtml(v.timeAgo);
    }

    std::string html;
    html += "<article class=\"yt-related-card\" onclick=\"window.ytWatch('" + jsId + "')\">";
    html += "  <div class=\"yt-related-thumb-wrap\">";
    html += "    <img src=\"" + np::escapeHtml(v.thumbnail) + "\" alt=\"" + np::escapeHtml(v.title)
          + "\" class=\"yt-thumb\" loading=\"lazy\" referrerpolicy=\"no-referrer\">";
    html += badgeHtml;
    html += "  </div>";
    html += "  <div class=\"yt-related-meta\">";
    html += "    <h4 class=\"yt-related-title\">" + np::escapeHtml(v.title) + "</h4>";
    html += "    <div class=\"yt-related-channel\">" + np::escapeHtml(v.channelTitle) + "</div>";
    html += "    <div class=\"yt-related-stats\">" + metaLine + "</div>";
    html += "  </div>";
    html += "</article>";
    return html;
}

} // namespace ui_yt

// ============================================================================
// MAIN YOUTUBE APPLICATION COMPONENT (Safe Static Lifetime)
// ============================================================================
class YouTubeAppComponent : public np::Component {
public:
    YouTubeAppComponent() : np::Component("yt-app") {}

    void renderMasthead(np::NovaBuilder& np, const std::string& currentQuery) {
        std::string qEsc = np::escapeHtml(currentQuery);
        np << R"html(
        <header class="yt-header">
            <div class="yt-header-left">
                <button type="button" class="yt-icon-btn" onclick="window.ytToggleSidebar()" aria-label="Guide" title="Guide">
                    <svg viewBox="0 0 24 24" width="24" height="24" fill="currentColor"><path d="M21 6H3V5h18v1zm0 5H3v1h18v-1zm0 6H3v1h18v-1z"/></svg>
                </button>
                <a href="/" class="yt-logo" onclick="event.preventDefault();window.ytGo('home');" title="YouTube Home">
                    <svg class="yt-logo-icon" viewBox="0 0 90 20" width="90" height="20" aria-hidden="true">
                        <g>
                            <path d="M27.9727 3.12324C27.6435 1.89323 26.6768 0.926623 25.4468 0.597366C23.2197 2.24288e-07 14.285 0 14.285 0C14.285 0 5.35042 2.24288e-07 3.12323 0.597366C1.89323 0.926623 0.926623 1.89323 0.597366 3.12324C2.24288e-07 5.35042 0 10 0 10C0 10 2.24288e-07 14.6496 0.597366 16.8768C0.926623 18.1068 1.89323 19.0734 3.12323 19.4026C5.35042 20 14.285 20 14.285 20C14.285 20 23.2197 20 25.4468 19.4026C26.6768 19.0734 27.6435 18.1068 27.9727 16.8768C28.5701 14.6496 28.5701 10 28.5701 10C28.5701 10 28.5677 5.35042 27.9727 3.12324Z" fill="#FF0000"></path>
                            <path d="M11.4253 14.2854L18.8477 10.0004L11.4253 5.71533V14.2854Z" fill="white"></path>
                        </g>
                        <g class="yt-wordmark" fill="currentColor">
                            <path d="M34.6024 13.0036L31.3945 1.41846H34.1932L35.3174 6.6701C35.6043 7.96361 35.8136 9.06662 35.95 9.97913H36.0323C36.1264 9.32532 36.3381 8.22937 36.665 6.68892L37.8291 1.41846H40.6278L37.3799 13.0036V18.561H34.6001V13.0036H34.6024Z"></path>
                            <path d="M41.4697 18.1937C40.9053 17.8127 40.5031 17.22 40.2632 16.4157C40.0257 15.6114 39.9058 14.5437 39.9058 13.2078V11.3898C39.9058 10.0422 40.0422 8.95805 40.315 8.14196C40.5878 7.32588 41.0135 6.72851 41.592 6.35457C42.1706 5.98063 42.9302 5.79248 43.871 5.79248C44.7976 5.79248 45.5384 5.98298 46.0981 6.36398C46.6555 6.74497 47.0647 7.34234 47.3234 8.15137C47.5821 8.96275 47.7115 10.0422 47.7115 11.3898V13.2078C47.7115 14.5437 47.5845 15.6161 47.3329 16.4251C47.0812 17.2365 46.672 17.8292 46.1075 18.2031C45.5431 18.5771 44.7764 18.7652 43.8098 18.7652C42.8126 18.7675 42.0342 18.5747 41.4697 18.1937ZM44.6353 16.2323C44.7905 15.8231 44.8705 15.1575 44.8705 14.2309V10.3292C44.8705 9.43077 44.7929 8.77225 44.6353 8.35833C44.4777 7.94206 44.2026 7.7351 43.8074 7.7351C43.4265 7.7351 43.156 7.94206 43.0008 8.35833C42.8432 8.77461 42.7656 9.43077 42.7656 10.3292V14.2309C42.7656 15.1575 42.8408 15.8254 42.9914 16.2323C43.1419 16.6415 43.4123 16.8461 43.8074 16.8461C44.2026 16.8461 44.4777 16.6415 44.6353 16.2323Z"></path>
                            <path d="M56.8154 18.5634H54.6094L54.3648 17.03H54.3037C53.7039 18.1871 52.8055 18.7656 51.6061 18.7656C50.7759 18.7656 50.1621 18.4928 49.767 17.9496C49.3719 17.4039 49.1743 16.5526 49.1743 15.3955V6.03751H51.9942V15.2308C51.9942 15.7906 52.0553 16.188 52.1776 16.4256C52.2999 16.6631 52.5045 16.783 52.7914 16.783C53.036 16.783 53.2712 16.7078 53.497 16.5573C53.7228 16.4067 53.8874 16.2162 53.9979 15.9858V6.03516H56.8154V18.5634Z"></path>
                            <path d="M64.4755 3.68758H61.6768V18.5629H58.9181V3.68758H56.1194V1.42041H64.4755V3.68758Z"></path>
                            <path d="M71.2768 18.5634H69.0708L68.8262 17.03H68.7651C68.1654 18.1871 67.267 18.7656 66.0675 18.7656C65.2373 18.7656 64.6235 18.4928 64.2284 17.9496C63.8333 17.4039 63.6357 16.5526 63.6357 15.3955V6.03751H66.4556V15.2308C66.4556 15.7906 66.5167 16.188 66.639 16.4256C66.7613 16.6631 66.9659 16.783 67.2529 16.783C67.4974 16.783 67.7326 16.7078 67.9584 16.5573C68.1842 16.4067 68.3488 16.2162 68.4593 15.9858V6.03516H71.2768V18.5634Z"></path>
                            <path d="M80.609 8.0387C80.4373 7.24849 80.1621 6.67699 79.7812 6.32186C79.4002 5.96674 78.8757 5.79035 78.2078 5.79035C77.6904 5.79035 77.2059 5.93616 76.7567 6.23014C76.3075 6.52412 75.9594 6.90747 75.7148 7.38489H75.6937V0.785645H72.9773V18.5608H75.3056L75.5925 17.3755H75.6537C75.8724 17.7988 76.1993 18.1304 76.6344 18.3774C77.0695 18.622 77.554 18.7443 78.0855 18.7443C79.038 18.7443 79.7412 18.3045 80.1904 17.4272C80.6396 16.5476 80.8653 15.1765 80.8653 13.3092V11.3266C80.8653 9.92722 80.7783 8.82892 80.609 8.0387ZM78.0243 13.1492C78.0243 14.0617 77.9867 14.7767 77.9114 15.2941C77.8362 15.8115 77.7115 16.1808 77.5328 16.3971C77.3564 16.6158 77.1165 16.724 76.8178 16.724C76.585 16.724 76.371 16.6699 76.1734 16.5594C75.9759 16.4512 75.816 16.2866 75.6937 16.0702V8.96062C75.7877 8.6196 75.9524 8.34209 76.1852 8.12337C76.4157 7.90465 76.6697 7.79646 76.9401 7.79646C77.2271 7.79646 77.4481 7.90935 77.6034 8.13278C77.7609 8.35855 77.8691 8.73485 77.9303 9.26636C77.9914 9.79787 78.022 10.5528 78.022 11.5335V13.1492H78.0243Z"></path>
                            <path d="M84.8657 13.8712C84.8657 14.6755 84.8892 15.2776 84.9363 15.6798C84.9833 16.0819 85.0821 16.3736 85.2326 16.5594C85.3831 16.7428 85.6136 16.8345 85.9264 16.8345C86.3474 16.8345 86.639 16.6699 86.7942 16.343C86.9518 16.0161 87.0365 15.4705 87.0506 14.7085L89.4824 14.8519C89.4965 14.9601 89.5035 15.1106 89.5035 15.3011C89.5035 16.4582 89.186 17.3237 88.5534 17.8952C87.9208 18.4667 87.0247 18.7536 85.8676 18.7536C84.4777 18.7536 83.504 18.3185 82.9466 17.446C82.3869 16.5735 82.1094 15.2259 82.1094 13.4008V11.2136C82.1094 9.33452 82.3987 7.96105 82.9772 7.09558C83.5558 6.2301 84.5459 5.79736 85.9499 5.79736C86.9165 5.79736 87.6597 5.97375 88.1771 6.32888C88.6945 6.684 89.059 7.23433 89.2707 7.98457C89.4824 8.7348 89.5882 9.76961 89.5882 11.0913V13.2362H84.8657V13.8712ZM85.2232 7.96811C85.0797 8.14449 84.9857 8.43377 84.9363 8.83593C84.8892 9.2381 84.8657 9.84722 84.8657 10.6657V11.5641H86.9283V10.6657C86.9283 9.86133 86.9001 9.25221 86.846 8.83593C86.7919 8.41966 86.6931 8.12803 86.5496 7.95635C86.4062 7.78702 86.1851 7.7 85.8864 7.7C85.5854 7.70235 85.3643 7.79172 85.2232 7.96811Z"></path>
                        </g>
                    </svg>
                    <span class="yt-country-code">US</span>
                </a>
            </div>
            <div class="yt-header-center">
                <form class="yt-search-form" nova-form="search_videos" nova-target="yt-app">
                    <div class="yt-search-box">
                        <input id="yt-search-input" type="text" name="q" value=")html" + qEsc + R"html(" placeholder="Search" autocomplete="off" aria-label="Search">
                        <button type="button" class="yt-search-clear" title="Clear search" onclick="window.ytClearSearch()" style="display:)html" + (qEsc.empty() ? "none" : "flex") + R"html(;">&times;</button>
                    </div>
                    <button type="submit" class="yt-search-btn" title="Search" aria-label="Search">
                        <svg viewBox="0 0 24 24" width="24" height="24" fill="currentColor"><path d="M20.87 20.17l-5.59-5.59C16.35 13.35 17 11.75 17 10c0-3.87-3.13-7-7-7s-7 3.13-7 7 3.13 7 7 7c1.75 0 3.35-.65 4.58-1.71l5.59 5.59.7-.71zM10 16c-3.31 0-6-2.69-6-6s2.69-6 6-6 6 2.69 6 6-2.69 6-6 6z"/></svg>
                    </button>
                </form>
                <button type="button" class="yt-mic-btn" onclick="window.ytVoiceSearch()" title="Search with your voice" aria-label="Search with your voice">
                    <svg viewBox="0 0 24 24" width="20" height="20" fill="currentColor"><path d="M12 3c-1.66 0-3 1.37-3 3.07v5.86c0 1.7 1.34 3.07 3 3.07s3-1.37 3-3.07V6.07C15 4.37 13.66 3 12 3zm6.5 9h-1c0 3.03-2.47 5.5-5.5 5.5S6.5 15.03 6.5 12h-1c0 3.24 2.39 5.93 5.5 6.41V21h2v-2.59c3.11-.48 5.5-3.17 5.5-6.41z"/></svg>
                </button>
            </div>
            <div class="yt-header-right">
                <button type="button" class="yt-create-btn" onclick="window.ytShowToast('Upload Studio coming soon')" title="Create">
                    <svg viewBox="0 0 24 24" width="20" height="20" fill="currentColor"><path d="M19 13h-6v6h-2v-6H5v-2h6V5h2v6h6v2z"/></svg>
                    <span>Create</span>
                </button>
                <button type="button" class="yt-icon-btn yt-notif-btn" onclick="window.ytShowToast('No new notifications')" title="Notifications" aria-label="Notifications">
                    <svg viewBox="0 0 24 24" width="24" height="24" fill="currentColor"><path d="M10 20h4c0 1.1-.9 2-2 2s-2-.9-2-2zm10-2.65V19H4v-1.65l2-1.88v-5.15C6 7.4 7.56 5.1 10 4.34v-.38c0-1.42 1.49-2.5 2.99-1.76.65.32 1.01 1.03 1.01 1.76v.39c2.44.75 4 3.06 4 5.98v5.15l2 1.87zM19 17.77l-2-1.88v-5.47c0-2.47-1.19-4.36-3.13-5.1-1.26-.53-2.64-.5-3.84.03C8.15 6.11 7 7.99 7 10.42v5.47l-2 1.88V18h14v-.23z"/></svg>
                </button>
                <button type="button" class="yt-icon-btn" onclick="window.toggleNovaTheme()" title="Toggle Appearance (Dark / Light)" aria-label="Toggle theme">
                    <svg class="yt-theme-moon" viewBox="0 0 24 24" width="22" height="22" fill="currentColor"><path d="M12.34 2.02C6.59 1.82 2 6.42 2 12c0 5.52 4.48 10 10 10 3.71 0 6.93-2.02 8.66-5.02-7.51-.25-12.09-8.43-8.32-14.96z"/></svg>
                    <svg class="yt-theme-sun" viewBox="0 0 24 24" width="22" height="22" fill="currentColor"><path d="M12 7c-2.76 0-5 2.24-5 5s2.24 5 5 5 5-2.24 5-5-2.24-5-5-5zM2 13h2c.55 0 1-.45 1-1s-.45-1-1-1H2c-.55 0-1 .45-1 1s.45 1 1 1zm18 0h2c.55 0 1-.45 1-1s-.45-1-1-1h-2c-.55 0-1 .45-1 1s.45 1 1 1zM11 2v2c0 .55.45 1 1 1s1-.45 1-1V2c0-.55-.45-1-1-1s-1 .45-1 1zm0 18v2c0 .55.45 1 1 1s1-.45 1-1v-2c0-.55-.45-1-1-1s-1 .45-1 1zM5.99 4.58a.996.996 0 00-1.41 0 .996.996 0 000 1.41l1.06 1.06c.39.39 1.03.39 1.41 0s.39-1.03 0-1.41L5.99 4.58zm12.37 12.37a.996.996 0 00-1.41 0 .996.996 0 000 1.41l1.06 1.06c.39.39 1.03.39 1.41 0a.996.996 0 000-1.41l-1.06-1.06zm1.06-10.96a.996.996 0 000-1.41.996.996 0 00-1.41 0l-1.06 1.06c-.39.39-.39 1.03 0 1.41s1.03.39 1.41 0l1.06-1.06zM7.05 18.36a.996.996 0 000-1.41.996.996 0 00-1.41 0l-1.06 1.06c-.39.39-.39 1.03 0 1.41s1.03.39 1.41 0l1.06-1.06z"/></svg>
                </button>
                <button type="button" class="yt-user-avatar" onclick="window.ytGo('liked')" title="Your Library">Y</button>
            </div>
        </header>
        )html";
    }

    void renderSidebar(np::NovaBuilder& np, const std::string& mode, bool isOpen) {
        auto navCls = [&mode](const std::string& target) -> std::string {
            return (mode == target) ? "yt-nav-item active" : "yt-nav-item";
        };
        std::string sbCls = isOpen ? "yt-sidebar" : "yt-sidebar yt-sidebar-mini";
        auto subs = db_yt::getSubscriptions();

        np << "<aside class=\"" + sbCls + "\">";
        np << "  <nav class=\"yt-nav-section\">";
        np << "    <button type=\"button\" class=\"" + navCls("home") + "\" onclick=\"window.ytGo('home')\">"
              "<svg viewBox=\"0 0 24 24\" width=\"24\" height=\"24\" fill=\"currentColor\"><path d=\"M4 10V21h6v-6h4v6h6V10L12 3z\"/></svg>"
              "<span>Home</span></button>";
        np << "    <button type=\"button\" class=\"" + navCls("shorts") + "\" onclick=\"window.ytGo('shorts')\">"
              "<svg viewBox=\"0 0 24 24\" width=\"24\" height=\"24\" fill=\"currentColor\"><path d=\"M17.77 10.32l-1.2-.5L18 9.06c1.84-.96 2.53-3.23 1.56-5.06s-3.24-2.53-5.07-1.56L6 6.94c-1.29.68-2.07 2.04-2 3.49.07 1.42.93 2.67 2.22 3.25.03.01 1.2.5 1.2.5L6 14.93c-1.83.97-2.53 3.24-1.56 5.07.97 1.83 3.24 2.53 5.07 1.56l8.5-4.5c1.29-.68 2.06-2.04 1.99-3.49-.07-1.42-.94-2.68-2.23-3.25zM10 14.65v-5.3L15 12l-5 2.65z\"/></svg>"
              "<span>Shorts</span></button>";
        np << "    <button type=\"button\" class=\"" + navCls("subscriptions") + "\" onclick=\"window.ytGo('subscriptions')\">"
              "<svg viewBox=\"0 0 24 24\" width=\"24\" height=\"24\" fill=\"currentColor\"><path d=\"M10 18v-6l5 3-5 3zm7-15H7v1h10V3zm3 3H4v1h16V6zm2 3H2v12h20V9zM3 10h18v10H3V10z\"/></svg>"
              "<span>Subscriptions</span></button>";
        np << "  </nav>";

        if (isOpen) {
            np << "  <hr class=\"yt-nav-divider\">";
            np << "  <nav class=\"yt-nav-section\">";
            np << "    <div class=\"yt-nav-heading\">You &rsaquo;</div>";
            np << "    <button type=\"button\" class=\"" + navCls("history") + "\" onclick=\"window.ytGo('history')\">"
                  "<svg viewBox=\"0 0 24 24\" width=\"24\" height=\"24\" fill=\"currentColor\"><path d=\"M14.97 16.95L10 13.87V7h2v5.76l4.03 2.49-1.06 1.7zM22 12c0 5.51-4.49 10-10 10s-10-4.49-10-10h1c0 4.96 4.04 9 9 9s9-4.04 9-9-4.04-9-9-9C8.81 3 5.92 4.64 4.28 7.38c-.11.18-.22.37-.31.56L3.94 8H8v1H1.96V3h1v4.74c.04-.09.07-.17.11-.25.11-.22.23-.42.35-.63C5.22 3.86 8.51 2 12 2c5.51 0 10 4.49 10 10z\"/></svg>"
                  "<span>History</span></button>";
            np << "    <button type=\"button\" class=\"" + navCls("watch_later") + "\" onclick=\"window.ytGo('watch_later')\">"
                  "<svg viewBox=\"0 0 24 24\" width=\"24\" height=\"24\" fill=\"currentColor\"><path d=\"M14.97 16.95L10 13.87V7h2v5.76l4.03 2.49-1.06 1.7zM12 3c-4.96 0-9 4.04-9 9s4.04 9 9 9 9-4.04 9-9-4.04-9-9-9m0-1c5.52 0 10 4.48 10 10s-4.48 10-10 10S2 17.52 2 12 6.48 2 12 2z\"/></svg>"
                  "<span>Watch later</span></button>";
            np << "    <button type=\"button\" class=\"" + navCls("liked") + "\" onclick=\"window.ytGo('liked')\">"
                  "<svg viewBox=\"0 0 24 24\" width=\"24\" height=\"24\" fill=\"currentColor\"><path d=\"M18.77 11h-4.23l1.52-4.94C16.38 5.03 15.54 4 14.38 4c-.58 0-1.14.24-1.52.65L7 11H3v10h4h1h9.43c1.06 0 1.98-.67 2.19-1.61l1.34-6C21.23 12.15 20.18 11 18.77 11zM7 20H4v-8h3v8zm12.98-6.83l-1.34 6c-.1.43-.59.83-1.21.83H8v-8.61l5.6-6.06c.19-.21.48-.33.78-.33.49 0 .84.43.72.81l-1.52 4.94L13.18 12h1.35h4.23c.41 0 .8.17 1.03.46.12.15.25.4.19.71z\"/></svg>"
                  "<span>Liked videos</span></button>";
            np << "  </nav>";

            if (!subs.empty()) {
                np << "  <hr class=\"yt-nav-divider\">";
                np << "  <nav class=\"yt-nav-section\">";
                np << "    <div class=\"yt-nav-heading\">Subscriptions</div>";
                for (const auto& s : subs) {
                    std::string chName = s.count("channel_title") ? s.at("channel_title") : "";
                    std::string chAvatar = s.count("avatar") ? s.at("avatar") : "";
                    np << "    <button type=\"button\" class=\"yt-nav-item\" onclick=\"window.ytSearch('" + ui_yt::escapeAttrJs(chName) + "')\">"
                       << ui_yt::avatarHtml(chAvatar, chName, "yt-nav-sub-avatar")
                       << "<span>" + np::escapeHtml(chName) + "</span></button>";
                }
                np << "  </nav>";
            }

            np << "  <hr class=\"yt-nav-divider\">";
            np << "  <nav class=\"yt-nav-section\">";
            np << "    <div class=\"yt-nav-heading\">Explore</div>";
            np << "    <button type=\"button\" class=\"" + navCls("trending") + "\" onclick=\"window.ytGo('trending')\">"
                  "<svg viewBox=\"0 0 24 24\" width=\"24\" height=\"24\" fill=\"currentColor\"><path d=\"M19 3.87v9.77C19 17.7 15.86 21 12 21s-7-3.3-7-7.37c0-2.16.92-4.23 2.51-5.67l1.82-1.65 1.15 2.09c.45.82 1.18 1.4 2.05 1.63-.05-1.15.25-2.3.87-3.27L16.37 2l2.63 1.87z\"/></svg>"
                  "<span>Trending</span></button>";
            np << "    <button type=\"button\" class=\"yt-nav-item\" onclick=\"window.ytCategory('10')\">"
                  "<svg viewBox=\"0 0 24 24\" width=\"24\" height=\"24\" fill=\"currentColor\"><path d=\"M12 4v9.38c-.73-.84-1.8-1.38-3-1.38-2.21 0-4 1.79-4 4s1.79 4 4 4 4-1.79 4-4V8h6V4h-7z\"/></svg>"
                  "<span>Music</span></button>";
            np << "    <button type=\"button\" class=\"yt-nav-item\" onclick=\"window.ytCategory('20')\">"
                  "<svg viewBox=\"0 0 24 24\" width=\"24\" height=\"24\" fill=\"currentColor\"><path d=\"M17 4H7C4.24 4 2 6.24 2 9v6c0 2.76 2.24 5 5 5h10c2.76 0 5-2.24 5-5V9c0-2.76-2.24-5-5-5zM9 13H7v2H5v-2H3v-2h2V9h2v2h2v2zm8.5 1c-.83 0-1.5-.67-1.5-1.5s.67-1.5 1.5-1.5 1.5.67 1.5 1.5-.67 1.5-1.5 1.5zm-2.5-3c-.83 0-1.5-.67-1.5-1.5S14.17 8 15 8s1.5.67 1.5 1.5S15.83 11 15 11z\"/></svg>"
                  "<span>Gaming</span></button>";
            np << "    <button type=\"button\" class=\"yt-nav-item\" onclick=\"window.ytCategory('25')\">"
                  "<svg viewBox=\"0 0 24 24\" width=\"24\" height=\"24\" fill=\"currentColor\"><path d=\"M11 11v6H7v-6h4m1-1H6v8h6v-8zM3 3v18h18V3H3zm17 17H4V4h16v16zm-2-9h-5v1h5v-1zm0 2h-5v1h5v-1zm0 2h-5v1h5v-1zm0 2h-5v1h5v-1z\"/></svg>"
                  "<span>News</span></button>";
            np << "    <button type=\"button\" class=\"yt-nav-item\" onclick=\"window.ytCategory('17')\">"
                  "<svg viewBox=\"0 0 24 24\" width=\"24\" height=\"24\" fill=\"currentColor\"><path d=\"M18 5V2H6v3H3v6l3.23 1.61c.7 2.5 2.97 4.34 5.69 4.38L8 19v3h8v-3l-3.92-2.01c2.72-.04 4.99-1.88 5.69-4.38L21 11V5h-3z\"/></svg>"
                  "<span>Sports</span></button>";
            np << "  </nav>";

            np << "  <div class=\"yt-sidebar-footer\">";
            np << "    <div>About &middot; Press &middot; Copyright</div>";
            np << "    <div>Terms &middot; Privacy &middot; Policy</div>";
            np << "    <div class=\"yt-footer-copy\">&copy; 2026 NovaCPP YouTube Clone</div>";
            np << "  </div>";
        }
        np << "</aside>";
    }

    void renderChips(np::NovaBuilder& np, const std::string& activeCat) {
        np << "<div class=\"yt-chips-bar\" id=\"yt-chips-bar\">";
        for (const auto& cat : YouTubeService::getCategories()) {
            std::string cls = (cat.id == activeCat) ? "yt-chip active" : "yt-chip";
            np << "<button type=\"button\" class=\"" + cls + "\" data-cat-id=\"" + cat.id + "\" onclick=\"window.ytCategory('" + cat.id + "')\">"
               << np::escapeHtml(cat.label) + "</button>";
        }
        np << "</div>";
    }

    void renderHomeGrid(np::NovaBuilder& np, const std::string& activeCat, bool isTrending = false) {
        if (!isTrending) {
            renderChips(np, activeCat);
        } else {
            np << "<div class=\"yt-page-header\">"
                  "<div class=\"yt-page-icon yt-trending-icon\">"
                  "<svg viewBox=\"0 0 24 24\" width=\"32\" height=\"32\" fill=\"white\"><path d=\"M19 3.87v9.77C19 17.7 15.86 21 12 21s-7-3.3-7-7.37c0-2.16.92-4.23 2.51-5.67l1.82-1.65 1.15 2.09c.45.82 1.18 1.4 2.05 1.63-.05-1.15.25-2.3.87-3.27L16.37 2l2.63 1.87z\"/></svg>"
                  "</div><h1>Trending</h1></div>";
        }

        auto page = YouTubeService::getTrendingVideosPage(isTrending ? "0" : activeCat, 24, "");
        if (page.items.empty()) {
            np << "<div class=\"yt-empty-state\">"
                  "<h2>Unable to load videos</h2>"
                  "<p>Check your <code>YOUTUBE_DATA_API_KEY</code> in <code>.env</code> or your internet connection.</p>"
                  "<button type=\"button\" class=\"yt-pill-btn\" onclick=\"window.ytGo('home')\">Retry</button>"
                  "</div>";
            return;
        }

        np << "<div class=\"yt-video-grid\" id=\"yt-video-grid\">";
        for (const auto& v : page.items) {
            np << ui_yt::videoCardHtml(v);
        }
        np << "</div>";
        if (!page.nextPageToken.empty()) {
            std::string catParam = isTrending ? "0" : activeCat;
            std::string modeParam = isTrending ? "trending" : "home";
            np << "<div id=\"yt-scroll-sentinel\" class=\"yt-scroll-sentinel\" "
                  "data-mode=\"" + modeParam + "\" data-cat=\"" + np::escapeHtml(catParam) + "\" data-q=\"\" "
                  "data-next-token=\"" + np::escapeHtml(page.nextPageToken) + "\">"
                  "<div class=\"yt-spinner\" aria-label=\"Loading more videos\"></div>"
                  "</div>";
        }
    }

    void renderSearchResults(np::NovaBuilder& np, const std::string& query) {
        renderChips(np, "0");
        auto page = YouTubeService::searchVideosPage(query, 24, "");
        if (page.items.empty()) {
            np << "<div class=\"yt-empty-state\">"
                  "<h2>No results found for &ldquo;" + np::escapeHtml(query) + "&rdquo;</h2>"
                  "<p>Try different keywords or check your spelling.</p>"
                  "</div>";
            return;
        }
        np << "<div class=\"yt-search-list\" id=\"yt-search-list\">";
        for (const auto& v : page.items) {
            np << ui_yt::searchRowCardHtml(v);
        }
        np << "</div>";
        if (!page.nextPageToken.empty()) {
            np << "<div id=\"yt-scroll-sentinel\" class=\"yt-scroll-sentinel\" "
                  "data-mode=\"search\" data-cat=\"0\" data-q=\"" + np::escapeHtml(query) + "\" "
                  "data-next-token=\"" + np::escapeHtml(page.nextPageToken) + "\">"
                  "<div class=\"yt-spinner\" aria-label=\"Loading more videos\"></div>"
                  "</div>";
        }
    }

    void renderWatchView(np::NovaBuilder& np, const std::string& videoId) {
        VideoItem v = YouTubeService::getVideoDetails(videoId);
        if (v.id.empty()) {
            np << "<div class=\"yt-empty-state\"><h2>Video not found</h2>"
                  "<button type=\"button\" class=\"yt-pill-btn\" onclick=\"window.ytGo('home')\">Back to Home</button></div>";
            return;
        }

        db_yt::recordHistory(v);
        bool liked = db_yt::isVideoLiked(v.id);
        bool saved = db_yt::isVideoSaved(v.id);
        bool subbed = db_yt::isSubscribed(v.channelId);
        bool descOpen = (g_descExpanded.get() != 0);

        auto related = YouTubeService::getRelatedVideos(v, 14);
        auto localComments = db_yt::getLocalComments(v.id);
        auto ytComments = YouTubeService::getVideoComments(v.id, 18);
        size_t totalComments = localComments.size() + ytComments.size();

        std::string jsId = ui_yt::escapeAttrJs(v.id);
        std::string uploadDate = YouTubeService::formatUploadDate(v.publishedAt);
        std::string subBtnCls = subbed ? "yt-sub-btn subscribed" : "yt-sub-btn";
        std::string subBtnTxt = subbed ? "Subscribed" : "Subscribe";
        std::string likeCls = liked ? "yt-action-pill-half active" : "yt-action-pill-half";
        std::string saveCls = saved ? "yt-action-pill active" : "yt-action-pill";
        std::string saveTxt = saved ? "Saved" : "Save";

        np << "<div class=\"yt-watch-layout\">";
        // Primary column
        np << "  <div class=\"yt-watch-primary\">";
        np << "    <div class=\"yt-player-wrap\">";
        np << "      <iframe src=\"https://www.youtube.com/embed/" + np::escapeHtml(v.id)
              + "?autoplay=1&rel=0&modestbranding=1\" title=\"" + np::escapeHtml(v.title)
              + "\" frameborder=\"0\" allow=\"accelerometer; autoplay; clipboard-write; encrypted-media; gyroscope; picture-in-picture; web-share\" "
                "referrerpolicy=\"strict-origin-when-cross-origin\" allowfullscreen></iframe>";
        np << "    </div>";
        np << "    <h1 class=\"yt-watch-title\">" + np::escapeHtml(v.title) + "</h1>";

        // Channel & Actions bar
        np << "    <div class=\"yt-watch-owner-row\">";
        np << "      <div class=\"yt-owner-left\">";
        np << "        <div class=\"yt-owner-avatar\" onclick=\"window.ytSearch('" + ui_yt::escapeAttrJs(v.channelTitle) + "')\">"
           << ui_yt::avatarHtml(v.channelAvatar, v.channelTitle, "yt-avatar-lg") << "</div>";
        np << "        <div class=\"yt-owner-info\">";
        np << "          <div class=\"yt-owner-name\" onclick=\"window.ytSearch('" + ui_yt::escapeAttrJs(v.channelTitle) + "')\">"
           << np::escapeHtml(v.channelTitle) << ui_yt::kVerifiedSvg << "</div>";
        if (!v.subscriberCountText.empty()) {
            np << "          <div class=\"yt-owner-subs\">" + np::escapeHtml(v.subscriberCountText) + "</div>";
        }
        np << "        </div>";
        np << "        <button type=\"button\" class=\"" + subBtnCls + "\" onclick=\"window.ytToggleSub('" + jsId + "')\">" + subBtnTxt + "</button>";
        np << "      </div>";

        np << "      <div class=\"yt-owner-actions\">";
        np << "        <div class=\"yt-like-group\">";
        np << "          <button type=\"button\" class=\"" + likeCls + "\" onclick=\"window.ytToggleLike('" + jsId + "')\" title=\"I like this\">"
              "<svg viewBox=\"0 0 24 24\" width=\"20\" height=\"20\" fill=\"currentColor\"><path d=\"M18.77 11h-4.23l1.52-4.94C16.38 5.03 15.54 4 14.38 4c-.58 0-1.14.24-1.52.65L7 11H3v10h4h1h9.43c1.06 0 1.98-.67 2.19-1.61l1.34-6C21.23 12.15 20.18 11 18.77 11zM7 20H4v-8h3v8zm12.98-6.83l-1.34 6c-.1.43-.59.83-1.21.83H8v-8.61l5.6-6.06c.19-.21.48-.33.78-.33.49 0 .84.43.72.81l-1.52 4.94L13.18 12h1.35h4.23c.41 0 .8.17 1.03.46.12.15.25.4.19.71z\"/></svg>"
              "<span>" + np::escapeHtml(v.likeCountText) + "</span></button>";
        np << "          <span class=\"yt-like-sep\"></span>";
        np << "          <button type=\"button\" class=\"yt-action-pill-half\" onclick=\"window.ytShowToast('Feedback saved')\" title=\"I dislike this\">"
              "<svg viewBox=\"0 0 24 24\" width=\"20\" height=\"20\" fill=\"currentColor\"><path d=\"M17 4h-1H6.57C5.5 4 4.59 4.67 4.38 5.61l-1.34 6C2.77 12.85 3.82 14 5.23 14h4.23l-1.52 4.94C7.62 19.97 8.46 21 9.62 21c.58 0 1.14-.24 1.52-.65L17 14h4V4h-4zm-6.6 15.67c-.19.21-.48.33-.78.33-.49 0-.84-.43-.72-.81l1.52-4.94L10.82 13H9.47 5.23c-.41 0-.8-.17-1.03-.46-.12-.15-.25-.4-.19-.71l1.34-6c.1-.43.59-.83 1.21-.83H16v8.61l-5.6 6.06zM20 13h-3V5h3v8z\"/></svg>"
              "</button>";
        np << "        </div>";
        np << "        <button type=\"button\" class=\"yt-action-pill\" onclick=\"window.ytShare('" + jsId + "')\">"
              "<svg viewBox=\"0 0 24 24\" width=\"20\" height=\"20\" fill=\"currentColor\"><path d=\"M15 5.63L20.66 12 15 18.37V14h-1c-3.96 0-7.14 1-9.75 3.09 1.84-4.07 5.11-6.4 9.89-7.1l.86-.13V5.63M14 3v6C6.22 10.13 3.11 15.33 2 21c2.78-3.97 6.44-6 12-6v6l8-9-8-9z\"/></svg>"
              "<span>Share</span></button>";
        np << "        <button type=\"button\" class=\"" + saveCls + "\" onclick=\"window.ytToggleSave('" + jsId + "')\">"
              "<svg viewBox=\"0 0 24 24\" width=\"20\" height=\"20\" fill=\"currentColor\"><path d=\"M22 13h-4v4h-2v-4h-4v-2h4V7h2v4h4v2zm-8-6H2v1h12V7zM2 12h8v-1H2v1zm0 4h8v-1H2v1z\"/></svg>"
              "<span>" + saveTxt + "</span></button>";
        np << "      </div>";
        np << "    </div>";

        // Expandable description box
        std::string descCls = descOpen ? "yt-description-box expanded" : "yt-description-box";
        np << "    <div class=\"" + descCls + "\" onclick=\"window.ytToggleDesc()\">";
        np << "      <div class=\"yt-desc-meta\"><strong>" + np::escapeHtml(v.viewCountText) + "</strong> &nbsp;&bull;&nbsp; <strong>" + np::escapeHtml(uploadDate) + "</strong></div>";
        np << "      <div class=\"yt-desc-text\">" + ui_yt::formatDescriptionHtml(v.description.empty() ? "No description provided." : v.description) + "</div>";
        np << "      <div class=\"yt-desc-toggle\">" + std::string(descOpen ? "Show less" : "...more") + "</div>";
        np << "    </div>";

        // Comments section
        np << "    <section class=\"yt-comments-section\">";
        np << "      <div class=\"yt-comments-header\"><h2>" + (v.commentCountText.empty() ? std::to_string(totalComments) : YouTubeService::formatCompactCount(std::stoull(v.commentCountText))) + " Comments</h2></div>";
        np << "      <form class=\"yt-comment-form\" nova-form=\"post_comment\" nova-target=\"yt-app\">";
        np << "        <input type=\"hidden\" name=\"video_id\" value=\"" + np::escapeHtml(v.id) + "\">";
        np << "        <span class=\"yt-avatar yt-avatar-fallback\" style=\"background:#065fd4;\">Y</span>";
        np << "        <div class=\"yt-comment-input-wrap\">";
        np << "          <input type=\"text\" name=\"text\" placeholder=\"Add a comment...\" required autocomplete=\"off\">";
        np << "          <div class=\"yt-comment-submit-row\">";
        np << "            <button type=\"submit\" class=\"yt-comment-btn\">Comment</button>";
        np << "          </div>";
        np << "        </div>";
        np << "      </form>";

        for (const auto& c : localComments) {
            np << "      <div class=\"yt-comment-item\">";
            np << "        <span class=\"yt-avatar yt-avatar-fallback\" style=\"background:#065fd4;\">Y</span>";
            np << "        <div class=\"yt-comment-body\">";
            np << "          <div class=\"yt-comment-author\"><strong>@" + np::escapeHtml(c.authorName) + "</strong> <span>" + np::escapeHtml(c.timeAgo) + " &middot; You</span></div>";
            np << "          <p class=\"yt-comment-text\">" + np::escapeHtml(c.text) + "</p>";
            np << "        </div>";
            np << "      </div>";
        }
        for (const auto& c : ytComments) {
            np << "      <div class=\"yt-comment-item\">";
            np << "        " + ui_yt::avatarHtml(c.authorAvatar, c.authorName, "yt-avatar");
            np << "        <div class=\"yt-comment-body\">";
            np << "          <div class=\"yt-comment-author\"><strong>" + np::escapeHtml(c.authorName) + "</strong> <span>" + np::escapeHtml(c.timeAgo) + "</span></div>";
            np << "          <p class=\"yt-comment-text\">" + np::escapeHtml(c.text) + "</p>";
            np << "          <div class=\"yt-comment-actions\">";
            np << "            <svg viewBox=\"0 0 24 24\" width=\"16\" height=\"16\" fill=\"currentColor\"><path d=\"M18.77 11h-4.23l1.52-4.94C16.38 5.03 15.54 4 14.38 4c-.58 0-1.14.24-1.52.65L7 11H3v10h4h1h9.43c1.06 0 1.98-.67 2.19-1.61l1.34-6C21.23 12.15 20.18 11 18.77 11z\"/></svg>";
            if (!c.likeCountText.empty()) np << "<span>" + np::escapeHtml(c.likeCountText) + "</span>";
            np << "          </div>";
            np << "        </div>";
            np << "      </div>";
        }
        np << "    </section>";
        np << "  </div>";

        // Secondary column (Up next)
        np << "  <aside class=\"yt-watch-secondary\">";
        np << "    <div class=\"yt-related-heading\">Up next</div>";
        for (const auto& rv : related) {
            np << ui_yt::relatedCardHtml(rv);
        }
        np << "  </aside>";
        np << "</div>";
    }

    void renderShortsView(np::NovaBuilder& np) {
        auto shorts = YouTubeService::getShortsVideos(12);
        if (shorts.empty()) {
            np << "<div class=\"yt-empty-state\"><h2>Shorts unavailable</h2>"
                  "<button type=\"button\" class=\"yt-pill-btn\" onclick=\"window.ytGo('home')\">Back to Home</button></div>";
            return;
        }
        int idx = g_shortIndex.get();
        if (idx < 0) idx = 0;
        if (idx >= static_cast<int>(shorts.size())) idx = static_cast<int>(shorts.size()) - 1;
        const auto& v = shorts[idx];
        bool liked = db_yt::isVideoLiked(v.id);
        std::string jsId = ui_yt::escapeAttrJs(v.id);

        np << "<div class=\"yt-shorts-stage\">";
        np << "  <div class=\"yt-short-player-card\">";
        np << "    <iframe src=\"https://www.youtube.com/embed/" + np::escapeHtml(v.id)
              + "?autoplay=1&rel=0&modestbranding=1\" title=\"" + np::escapeHtml(v.title)
              + "\" frameborder=\"0\" allow=\"accelerometer; autoplay; clipboard-write; encrypted-media; gyroscope; picture-in-picture\" allowfullscreen></iframe>";
        np << "    <div class=\"yt-short-overlay\">";
        np << "      <div class=\"yt-short-channel\">" + ui_yt::avatarHtml(v.channelAvatar, v.channelTitle, "yt-avatar-sm")
              + "<span>@" + np::escapeHtml(v.channelTitle) + "</span>"
              + "<button type=\"button\" class=\"yt-sub-btn yt-sub-sm\" onclick=\"window.ytToggleSub('" + jsId + "')\">Subscribe</button></div>";
        np << "      <p class=\"yt-short-title\">" + np::escapeHtml(v.title) + "</p>";
        np << "    </div>";
        np << "  </div>";
        np << "  <div class=\"yt-shorts-rail\">";
        np << "    <button type=\"button\" class=\"yt-short-action" + std::string(liked ? " active" : "") + "\" onclick=\"window.ytToggleLike('" + jsId + "')\">"
              "<svg viewBox=\"0 0 24 24\" width=\"24\" height=\"24\" fill=\"currentColor\"><path d=\"M18.77 11h-4.23l1.52-4.94C16.38 5.03 15.54 4 14.38 4c-.58 0-1.14.24-1.52.65L7 11H3v10h4h1h9.43c1.06 0 1.98-.67 2.19-1.61l1.34-6C21.23 12.15 20.18 11 18.77 11z\"/></svg>"
              "<span>" + np::escapeHtml(v.likeCountText) + "</span></button>";
        np << "    <button type=\"button\" class=\"yt-short-action\" onclick=\"window.ytWatch('" + jsId + "')\">"
              "<svg viewBox=\"0 0 24 24\" width=\"24\" height=\"24\" fill=\"currentColor\"><path d=\"M20 2H4c-1.1 0-2 .9-2 2v18l4-4h14c1.1 0 2-.9 2-2V4c0-1.1-.9-2-2-2z\"/></svg>"
              "<span>Comments</span></button>";
        np << "    <button type=\"button\" class=\"yt-short-action\" onclick=\"window.ytShare('" + jsId + "')\">"
              "<svg viewBox=\"0 0 24 24\" width=\"24\" height=\"24\" fill=\"currentColor\"><path d=\"M15 5.63L20.66 12 15 18.37V14h-1c-3.96 0-7.14 1-9.75 3.09 1.84-4.07 5.11-6.4 9.89-7.1l.86-.13V5.63M14 3v6C6.22 10.13 3.11 15.33 2 21c2.78-3.97 6.44-6 12-6v6l8-9-8-9z\"/></svg>"
              "<span>Share</span></button>";
        np << "    <div class=\"yt-shorts-nav\">";
        np << "      <button type=\"button\" class=\"yt-short-nav-btn\" onclick=\"window.ytShortStep(-1)\" title=\"Previous Short\">&uarr;</button>";
        np << "      <button type=\"button\" class=\"yt-short-nav-btn\" onclick=\"window.ytShortStep(1)\" title=\"Next Short\">&darr;</button>";
        np << "    </div>";
        np << "  </div>";
        np << "</div>";
    }

    void renderSavedList(np::NovaBuilder& np, const std::string& heading, const std::string& table,
                         const std::string& orderCol, const std::string& emptyMsg, bool showClearHistory = false) {
        auto videos = db_yt::queryVideoTable(table, orderCol);
        np << "<div class=\"yt-page-header yt-page-header-row\"><h1>" + np::escapeHtml(heading) + "</h1>";
        if (showClearHistory && !videos.empty()) {
            np << "<button type=\"button\" class=\"yt-action-pill\" nova-click=\"clear_history\" nova-target=\"yt-app\">Clear watch history</button>";
        }
        np << "</div>";
        if (videos.empty()) {
            np << "<div class=\"yt-empty-state\"><h2>" + np::escapeHtml(emptyMsg) + "</h2>"
                  "<button type=\"button\" class=\"yt-pill-btn\" onclick=\"window.ytGo('home')\">Browse videos</button></div>";
            return;
        }
        np << "<div class=\"yt-video-grid\">";
        for (const auto& v : videos) {
            np << ui_yt::videoCardHtml(v);
        }
        np << "</div>";
    }

    void renderSubscriptionsView(np::NovaBuilder& np) {
        auto subs = db_yt::getSubscriptions();
        np << "<div class=\"yt-page-header\"><h1>Subscriptions</h1></div>";
        if (subs.empty()) {
            np << "<div class=\"yt-empty-state\"><h2>No subscriptions yet</h2>"
                  "<p>Open any video and click Subscribe to follow channels here.</p>"
                  "<button type=\"button\" class=\"yt-pill-btn\" onclick=\"window.ytGo('home')\">Discover channels</button></div>";
            return;
        }
        np << "<div class=\"yt-subs-strip\">";
        for (const auto& s : subs) {
            std::string chName = s.count("channel_title") ? s.at("channel_title") : "";
            std::string chAvatar = s.count("avatar") ? s.at("avatar") : "";
            std::string chSubs = s.count("subscriber_text") ? s.at("subscriber_text") : "";
            np << "<button type=\"button\" class=\"yt-sub-card\" onclick=\"window.ytSearch('" + ui_yt::escapeAttrJs(chName) + "')\">"
               << ui_yt::avatarHtml(chAvatar, chName, "yt-avatar-xl")
               << "<div class=\"yt-sub-card-name\">" + np::escapeHtml(chName) + "</div>"
               << "<div class=\"yt-sub-card-count\">" + np::escapeHtml(chSubs) + "</div>"
               << "</button>";
        }
        np << "</div>";
    }

    void render(np::NovaBuilder& np) override {
        std::string mode = g_viewMode.get();
        std::string activeCat = g_activeCategory.get();
        std::string query = g_searchQuery.get();
        bool isOpen = (g_sidebarOpen.get() != 0);
        if (mode == "watch") isOpen = false; // Auto-collapse sidebar on watch page like YouTube

        std::string shellCls = isOpen ? "yt-shell" : "yt-shell yt-shell-mini";
        if (mode == "watch") shellCls += " yt-shell-watch";

        np << "<div class=\"" + shellCls + "\">";
        np << "<div id=\"yt-progress-bar\" class=\"yt-progress-bar\"></div>";
        renderMasthead(np, query);
        np << "  <div class=\"yt-body\">";
        renderSidebar(np, mode, isOpen);
        np << "    <main class=\"yt-main\">";

        if (mode == "watch") {
            renderWatchView(np, g_activeVideoId.get());
        } else if (mode == "search") {
            renderSearchResults(np, query);
        } else if (mode == "shorts") {
            renderShortsView(np);
        } else if (mode == "trending") {
            renderHomeGrid(np, "0", true);
        } else if (mode == "history") {
            renderSavedList(np, "Watch history", "watch_history", "watched_at", "Your watch history is empty", true);
        } else if (mode == "watch_later") {
            renderSavedList(np, "Watch later", "watch_later", "added_at", "No videos saved for later");
        } else if (mode == "liked") {
            renderSavedList(np, "Liked videos", "liked_videos", "liked_at", "No liked videos yet");
        } else if (mode == "subscriptions") {
            renderSubscriptionsView(np);
        } else {
            renderHomeGrid(np, activeCat, false);
        }

        np << "    </main>";
        np << "  </div>";
        np << "  <div id=\"yt-toast\" class=\"yt-toast\" aria-live=\"polite\"></div>";
        np << "</div>";
    }
};

static YouTubeAppComponent g_ytApp;

// ============================================================================
// ACTION & ROUTE REGISTRATION
// ============================================================================
void registerYouTubeActions(np::NovaBuilder& np) {
    np.onClick("toggle_sidebar", []() {
        g_sidebarOpen = (g_sidebarOpen.get() == 0) ? 1 : 0;
    });

    np.onClick("toggle_desc", []() {
        g_descExpanded = (g_descExpanded.get() == 0) ? 1 : 0;
    });

    np.onClick("clear_history", []() {
        try { Database::execute("DELETE FROM watch_history;"); } catch (...) {}
    });

    np.onForm("nav_go", [](const std::map<std::string, std::string>& data) {
        std::string mode = data.count("mode") ? data.at("mode") : "home";
        g_viewMode = mode;
        g_descExpanded = 0;
        if (mode == "home") {
            g_searchQuery = "";
        }
    });

    np.onForm("select_category", [](const std::map<std::string, std::string>& data) {
        std::string catId = data.count("category_id") ? data.at("category_id") : "0";
        g_activeCategory = catId;
        g_viewMode = "home";
        g_searchQuery = "";
    });

    np.onForm("search_videos", [](const std::map<std::string, std::string>& data) {
        std::string q = data.count("q") ? data.at("q") : "";
        while (!q.empty() && std::isspace(static_cast<unsigned char>(q.front()))) q.erase(0, 1);
        while (!q.empty() && std::isspace(static_cast<unsigned char>(q.back()))) q.pop_back();
        g_searchQuery = q;
        g_viewMode = q.empty() ? "home" : "search";
    });

    np.onForm("watch_video", [](const std::map<std::string, std::string>& data) {
        std::string vid = data.count("video_id") ? data.at("video_id") : "";
        if (!vid.empty()) {
            g_activeVideoId = vid;
            g_viewMode = "watch";
            g_descExpanded = 0;
        }
    });

    np.onForm("toggle_like", [](const std::map<std::string, std::string>& data) {
        std::string vid = data.count("video_id") ? data.at("video_id") : g_activeVideoId.get();
        VideoItem v = YouTubeService::getVideoDetails(vid);
        db_yt::toggleLike(v);
    });

    np.onForm("toggle_save", [](const std::map<std::string, std::string>& data) {
        std::string vid = data.count("video_id") ? data.at("video_id") : g_activeVideoId.get();
        VideoItem v = YouTubeService::getVideoDetails(vid);
        db_yt::toggleSave(v);
    });

    np.onForm("toggle_sub", [](const std::map<std::string, std::string>& data) {
        std::string vid = data.count("video_id") ? data.at("video_id") : g_activeVideoId.get();
        VideoItem v = YouTubeService::getVideoDetails(vid);
        db_yt::toggleSubscribe(v);
    });

    np.onForm("post_comment", [](const std::map<std::string, std::string>& data) {
        std::string vid = data.count("video_id") ? data.at("video_id") : g_activeVideoId.get();
        std::string text = data.count("text") ? data.at("text") : "";
        while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) text.erase(0, 1);
        while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) text.pop_back();
        if (!vid.empty() && !text.empty()) {
            db_yt::addComment(vid, "You", text);
        }
    });

    np.onForm("short_step", [](const std::map<std::string, std::string>& data) {
        int delta = 0;
        try { delta = std::stoi(data.count("delta") ? data.at("delta") : "0"); } catch (...) {}
        int next = g_shortIndex.get() + delta;
        if (next < 0) next = 0;
        if (next > 11) next = 11;
        g_shortIndex = next;
    });

    // Infinite scroll pagination endpoint (appends cards without reloading #yt-app)
    np.json("/api/more-videos", [](const httplib::Request& req) -> np::JsonResponse {
        std::string mode = req.has_param("mode") ? req.get_param_value("mode") : "home";
        std::string cat = req.has_param("cat") ? req.get_param_value("cat") : "0";
        std::string q = req.has_param("q") ? req.get_param_value("q") : "";
        std::string pageToken = req.has_param("pageToken") ? req.get_param_value("pageToken") : "";

        VideoPage page;
        std::string html;
        if (mode == "search" && !q.empty()) {
            page = YouTubeService::searchVideosPage(q, 24, pageToken);
            for (const auto& v : page.items) {
                html += ui_yt::searchRowCardHtml(v);
            }
        } else {
            std::string effectiveCat = (mode == "trending") ? "0" : cat;
            page = YouTubeService::getTrendingVideosPage(effectiveCat, 24, pageToken);
            for (const auto& v : page.items) {
                html += ui_yt::videoCardHtml(v);
            }
        }

        std::string json = "{\"html\":\"" + np::escapeJsonString(html)
                         + "\",\"nextPageToken\":\"" + np::escapeJsonString(page.nextPageToken)
                         + "\",\"count\":" + std::to_string(page.items.size()) + "}";
        return np::JsonResponse::ok(json);
    });
}

void renderHomePage(np::RenderContext& np) {
    np.renderComponent(g_ytApp);
}

void renderAboutPage(np::RenderContext& np) {
    np.renderComponent(g_ytApp);
}
