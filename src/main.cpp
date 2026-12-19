#include "../novacpp/html.hpp"
#include "../novacpp/env.hpp"
#include "../novacpp/state.hpp"
#include "../novacpp/worker_pool.hpp"
#include "backend/Database.hpp"
#include "backend/Auth.hpp"
#include "backend/YouTubeService.hpp"
#ifndef NOVACPP_HAS_POSTGRES
#include "backend/NeonPostgresDriver.hpp"
#endif
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <thread>
#include <atomic>

// Async-signal-safe shutdown flag
static volatile std::sig_atomic_t g_shutdownRequested = 0;

void signalHandler(int /*signum*/) {
    g_shutdownRequested = 1;
}

// Forward declarations from frontend/App.cpp
void registerYouTubeActions(np::NovaBuilder& np);
void renderHomePage(np::RenderContext& np);

int main() {
    // 1. Load .env configuration (including YOUTUBE_DATA_API_KEY)
    np::loadEnv(".env");

    // Intercept SIGINT and SIGTERM for graceful shutdown
    std::signal(SIGINT, signalHandler);
#if defined(SIGTERM)
    std::signal(SIGTERM, signalHandler);
#endif

    np::NovaBuilder np;
    std::atomic<bool> appDone{false};
    std::thread signalWatcher([&np, &appDone]() {
        while (!appDone.load()) {
            if (g_shutdownRequested) {
                std::cout << "\n[NovaCPP] Caught termination signal. Initiating graceful drain..." << std::endl;
                np.stop();
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    });

    // 2. Initialize Database Pool (auto-selects PostgreSQL, SQLite, MySQL, or ODBC from DATABASE_URL)
#ifndef NOVACPP_HAS_POSTGRES
    np::registerNeonPostgresDriver();
#endif
    Database::connect();
    np::SqlDialect dbDialect = Database::dialect();
    std::string pkAuto = np::sqlDialect::autoIncrementPk(dbDialect);
    std::string bigInt = np::sqlDialect::bigIntType(dbDialect);

    // 3. Ensure YouTube Clone schema exists (portable DDL across PostgreSQL & SQLite)
    Database::execute(
        "CREATE TABLE IF NOT EXISTS liked_videos ("
        "  video_id TEXT PRIMARY KEY,"
        "  title TEXT NOT NULL,"
        "  channel_title TEXT,"
        "  channel_id TEXT,"
        "  thumbnail TEXT,"
        "  duration TEXT,"
        "  views_text TEXT,"
        "  channel_avatar TEXT,"
        "  liked_at " + bigInt + " DEFAULT 0"
        ");"
    );
    Database::execute(
        "CREATE TABLE IF NOT EXISTS watch_history ("
        "  video_id TEXT PRIMARY KEY,"
        "  title TEXT NOT NULL,"
        "  channel_title TEXT,"
        "  channel_id TEXT,"
        "  thumbnail TEXT,"
        "  duration TEXT,"
        "  views_text TEXT,"
        "  channel_avatar TEXT,"
        "  watched_at " + bigInt + " DEFAULT 0"
        ");"
    );
    Database::execute(
        "CREATE TABLE IF NOT EXISTS watch_later ("
        "  video_id TEXT PRIMARY KEY,"
        "  title TEXT NOT NULL,"
        "  channel_title TEXT,"
        "  channel_id TEXT,"
        "  thumbnail TEXT,"
        "  duration TEXT,"
        "  views_text TEXT,"
        "  channel_avatar TEXT,"
        "  added_at " + bigInt + " DEFAULT 0"
        ");"
    );
    Database::execute(
        "CREATE TABLE IF NOT EXISTS subscriptions ("
        "  channel_id TEXT PRIMARY KEY,"
        "  channel_title TEXT NOT NULL,"
        "  avatar TEXT,"
        "  subscriber_text TEXT,"
        "  subscribed_at " + bigInt + " DEFAULT 0"
        ");"
    );
    Database::execute(
        "CREATE TABLE IF NOT EXISTS user_comments ("
        "  id " + pkAuto + ","
        "  video_id TEXT NOT NULL,"
        "  author TEXT NOT NULL,"
        "  text TEXT NOT NULL,"
        "  likes INTEGER DEFAULT 0,"
        "  created_at " + bigInt + " DEFAULT 0"
        ");"
    );

    // 4. Initialize Auth subsystem
    Auth::initializeSessions();

    // 5. Register reactive actions and routes
    registerYouTubeActions(np);
    np.route("/", renderHomePage);

    np.json("/api/status", [](const httplib::Request&) -> np::JsonResponse {
        std::string apiState = YouTubeService::hasApiKey() ? "configured" : "missing";
        std::string dbName = np::sqlDialectName(Database::dialect());
        return np::JsonResponse::ok("{\"status\":\"online\",\"app\":\"YouTube Clone (NovaCPP)\",\"youtube_api\":\"" + apiState + "\",\"database\":\"" + dbName + "\"}");
    });

    if (YouTubeService::hasApiKey()) {
        std::cout << "[YouTube] Data API v3 key loaded from environment.\n";
    } else {
        std::cout << "[YouTube] WARNING: YOUTUBE_DATA_API_KEY is not set in .env.\n";
    }

    // 6. Start Live Server
    int port = std::stoi(np::getEnvOr("PORT", "8080"));
    np.listen(port);

    appDone.store(true);
    if (signalWatcher.joinable()) signalWatcher.join();
    return 0;
}
