#pragma once

#include "mcp_types.hpp"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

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
    void setSessionCapabilities(const std::string& session_id, const MCPClientCapabilities& caps);
    bool sessionSupportsMcpApp(const std::string& session_id) const;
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

    // Server-Sent Events (SSE) subscriber registry & notification fan-out (#232)
    using SSESubscriberId = std::uint64_t;
    static constexpr std::size_t kDefaultMaxSSEQueueSize = 128;
    static constexpr std::chrono::milliseconds kDefaultSSEKeepAliveInterval{15000};

    SSESubscriberId subscribeSSE(const std::string& session_id = "",
                                 std::function<void()> on_wake = {},
                                 std::size_t max_queue_size = kDefaultMaxSSEQueueSize);
    void unsubscribeSSE(SSESubscriberId id);
    bool popSSEEvent(SSESubscriberId id, std::string& out_frame,
                     std::chrono::milliseconds timeout = std::chrono::milliseconds::zero());
    std::optional<std::string> tryPopSSEEvent(SSESubscriberId id);
    bool isSSESubscriberClosed(SSESubscriberId id) const;
    std::size_t getSSESubscriberCount() const;

    std::size_t broadcastSSENotification(const std::string& method,
                                         const std::string& params_json = "");
    std::size_t sendSSENotificationToSession(const std::string& session_id,
                                             const std::string& method,
                                             const std::string& params_json = "");
    std::size_t broadcastSSEKeepAlive();
    void shutdownSSE();

    void setSSEKeepAliveInterval(std::chrono::milliseconds interval);
    std::chrono::milliseconds getSSEKeepAliveInterval() const;
    std::uint64_t getDroppedSSEFrameCount() const;

private:
    struct SSESubscriber {
        SSESubscriberId id = 0;
        std::string session_id;
        std::size_t max_queue_size = kDefaultMaxSSEQueueSize;
        std::function<void()> on_wake;
        mutable std::mutex mu;
        std::condition_variable cv;
        std::deque<std::string> queue;
        bool closed = false;
    };

    std::unordered_map<std::string, MCPSession> sessions_;
    mutable std::mutex sessions_mutex_;
    std::chrono::milliseconds session_timeout_;
    std::size_t max_sessions_ = kDefaultMaxSessions;

    mutable std::mutex sse_mutex_;
    std::unordered_map<SSESubscriberId, std::shared_ptr<SSESubscriber>> sse_subscribers_;
    SSESubscriberId next_sse_id_ = 1;
    bool sse_shutting_down_ = false;
    std::chrono::milliseconds sse_keepalive_interval_{kDefaultSSEKeepAliveInterval};
    std::atomic<std::uint64_t> sse_dropped_frames_{0};

    std::thread expiry_thread_;
    std::mutex timer_mutex_;
    std::condition_variable timer_cv_;
    std::chrono::milliseconds timer_interval_{0};
    bool timer_stop_ = false;

    // Helper methods
    std::string generateSessionId() const;
    bool isSessionExpired(const MCPSession& session) const;
    /// With sessions_mutex_ held: drop expired sessions, then the idlest ones,
    /// until there is room for one more. Returns the removed session IDs so the
    /// caller can close their SSE subscribers outside sessions_mutex_.
    std::vector<std::string> makeRoomLocked();
    static void closeSubscriber(const std::shared_ptr<SSESubscriber>& sub);
    void closeSubscribersForSession(const std::string& session_id);
    std::size_t pushFrameToSubscribers(const std::string& frame,
                                       const std::optional<std::string>& only_session_id,
                                       bool skip_if_nonempty);
    static std::string formatSSEDataNotification(const std::string& method,
                                                 const std::string& params_json);
};

} // namespace flapi
