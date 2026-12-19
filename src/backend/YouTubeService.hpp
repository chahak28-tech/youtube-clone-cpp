#pragma once

#include <string>
#include <vector>
#include <map>
#include <cstdint>

struct VideoItem {
    std::string id;
    std::string title;
    std::string description;
    std::string channelId;
    std::string channelTitle;
    std::string channelAvatar;
    std::string subscriberCountText;
    std::string thumbnail;
    std::string thumbnailHigh;
    std::string publishedAt;
    std::string timeAgo;
    std::string duration;       // formatted e.g. "12:34" or "LIVE"
    std::string viewCountRaw;
    std::string viewCountText;  // formatted e.g. "1.2M views"
    std::string likeCountRaw;
    std::string likeCountText;  // formatted e.g. "45K"
    std::string commentCountText;
    std::string categoryId;
    bool isLive = false;
    bool isShort = false;
};

struct CommentItem {
    std::string id;
    std::string authorName;
    std::string authorAvatar;
    std::string text;
    std::string publishedAt;
    std::string timeAgo;
    std::string likeCountText;
    int replyCount = 0;
    bool isLocalUser = false;
};

struct CategoryChip {
    std::string id;
    std::string label;
};

struct VideoPage {
    std::vector<VideoItem> items;
    std::string nextPageToken;
};

class YouTubeService {
public:
    static std::string getApiKey();
    static bool hasApiKey();

    static std::vector<CategoryChip> getCategories();

    static VideoPage getTrendingVideosPage(const std::string& categoryId = "0", int maxResults = 24, const std::string& pageToken = "");
    static VideoPage searchVideosPage(const std::string& query, int maxResults = 24, const std::string& pageToken = "");

    static std::vector<VideoItem> getTrendingVideos(const std::string& categoryId = "0", int maxResults = 24);
    static std::vector<VideoItem> searchVideos(const std::string& query, int maxResults = 24);
    static VideoItem getVideoDetails(const std::string& videoId);
    static std::vector<VideoItem> getRelatedVideos(const VideoItem& currentVideo, int maxResults = 16);
    static std::vector<VideoItem> getShortsVideos(int maxResults = 12);
    static std::vector<CommentItem> getVideoComments(const std::string& videoId, int maxResults = 20);

    // Formatting & utility helpers
    static std::string urlEncode(const std::string& value);
    static std::string formatCompactCount(uint64_t count);
    static std::string formatViewCount(const std::string& rawCount, bool isLive = false);
    static std::string formatLikeCount(const std::string& rawCount);
    static std::string formatSubscriberCount(const std::string& rawCount);
    static std::string formatDuration(const std::string& iso8601, bool isLive = false);
    static std::string formatTimeAgo(const std::string& isoDate);
    static std::string formatUploadDate(const std::string& isoDate);
    static std::string channelInitialColor(const std::string& name);
};
