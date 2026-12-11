#pragma once

#include "mcp_types.hpp"
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>

namespace flapi {

/// The legacy MCP sessions (Mcp-Session-Id): an echo for clients that expect
/// one, never an authorization carrier.
///
/// Bounded, because a session is minted before any host authorizer runs: at
/// most getMaxSessions() exist (creating one more drops the least recently
/// active), and an expiry timer (startExpiryTimer) removes idle ones even when
/// no request arrives.
class MCPSessionManager {
public:
    static constexpr std::size_t kDefaultMaxSessions = 1000;

    MCPSessionManager();
    /// Stops the expiry timer.
    ~MCPSessionManager();

    MCPSessionManager(const MCPSessionManager&) = delete;
    MCPSessionManager& operator=(const MCPSessionManager&) = delete;

    // Session management
    std::string createSession(const std::string& client_version = "",
                             const std::optional<MCPSession::AuthContext>& auth_context = std::nullopt);
    std::optional<MCPSession> getSession(const std::string& session_id);
    void updateSessionActivity(const std::string& session_id);
    void removeSession(const std::string& session_id);
    void cleanupExpiredSessions();

    // Session configuration
    void setSessionTimeout(std::chrono::milliseconds timeout);
    std::chrono::milliseconds getSessionTimeout() const;
    /// At most `max` sessions; throws std::invalid_argument for 0.
    void setMaxSessions(std::size_t max);
    std::size_t getMaxSessions() const;

    /// Runs cleanupExpiredSessions() every `interval` on a thread of its own,
    /// until the manager is destroyed. Calling it again changes the interval.
    void startExpiryTimer(std::chrono::milliseconds interval);

    // Session utilities
    bool isSessionValid(const std::string& session_id) const;
    size_t getActiveSessionCount() const;

    // Authentication utilities
    bool isSessionAuthenticated(const std::string& session_id) const;
    std::optional<MCPSession::AuthContext> getAuthContext(const std::string& session_id) const;

private:
    std::unordered_map<std::string, MCPSession> sessions_;
    mutable std::mutex sessions_mutex_;
    std::chrono::milliseconds session_timeout_;
    std::size_t max_sessions_ = kDefaultMaxSessions;

    std::thread expiry_thread_;
    std::mutex timer_mutex_;
    std::condition_variable timer_cv_;
    std::chrono::milliseconds timer_interval_{0};
    bool timer_stop_ = false;

    // Helper methods
    std::string generateSessionId() const;
    bool isSessionExpired(const MCPSession& session) const;
    /// With sessions_mutex_ held: drop expired sessions, then the idlest ones,
    /// until there is room for one more.
    void makeRoomLocked();
};

} // namespace flapi
