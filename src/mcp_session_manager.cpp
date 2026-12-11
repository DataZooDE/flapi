#include "include/mcp_session_manager.hpp"
#include "include/mcp_constants.hpp"
#include <random>
#include <sstream>
#include <iomanip>
#include <algorithm>
#include <stdexcept>

namespace flapi {

MCPSessionManager::MCPSessionManager()
    : session_timeout_(std::chrono::minutes(flapi::mcp::constants::DEFAULT_SESSION_TIMEOUT_MINUTES)) {
}

MCPSessionManager::~MCPSessionManager() {
    {
        std::lock_guard<std::mutex> lock(timer_mutex_);
        timer_stop_ = true;
    }
    timer_cv_.notify_all();
    if (expiry_thread_.joinable()) {
        expiry_thread_.join();
    }
}

void MCPSessionManager::startExpiryTimer(std::chrono::milliseconds interval) {
    if (interval <= std::chrono::milliseconds::zero()) {
        throw std::invalid_argument("the MCP session expiry interval must be positive");
    }
    {
        std::lock_guard<std::mutex> lock(timer_mutex_);
        timer_interval_ = interval;
        if (expiry_thread_.joinable()) {
            timer_cv_.notify_all();
            return;
        }
    }
    expiry_thread_ = std::thread([this] {
        std::unique_lock<std::mutex> lock(timer_mutex_);
        while (!timer_stop_) {
            const auto interval_now = timer_interval_;
            if (timer_cv_.wait_for(lock, interval_now, [&] { return timer_stop_ || timer_interval_ != interval_now; })) {
                continue;   // stopping, or a new interval
            }
            lock.unlock();
            cleanupExpiredSessions();
            lock.lock();
        }
    });
}

void MCPSessionManager::setMaxSessions(std::size_t max) {
    if (max == 0) {
        throw std::invalid_argument("the MCP session cap must be at least 1");
    }
    std::lock_guard<std::mutex> lock(sessions_mutex_);
    max_sessions_ = max;
}

std::size_t MCPSessionManager::getMaxSessions() const {
    std::lock_guard<std::mutex> lock(sessions_mutex_);
    return max_sessions_;
}

void MCPSessionManager::makeRoomLocked() {
    if (sessions_.size() < max_sessions_) {
        return;
    }
    for (auto it = sessions_.begin(); it != sessions_.end();) {
        it = isSessionExpired(it->second) ? sessions_.erase(it) : std::next(it);
    }
    while (sessions_.size() >= max_sessions_) {
        auto idlest = std::min_element(sessions_.begin(), sessions_.end(), [](const auto& a, const auto& b) {
            return a.second.last_activity < b.second.last_activity;
        });
        sessions_.erase(idlest);
    }
}

std::string MCPSessionManager::createSession(
    const std::string& client_version,
    const std::optional<MCPSession::AuthContext>& auth_context) {
    std::lock_guard<std::mutex> lock(sessions_mutex_);

    std::string session_id = generateSessionId();
    makeRoomLocked();

    MCPSession session;
    session.session_id = session_id;
    session.client_version = client_version;
    session.auth_context = auth_context;

    sessions_[session_id] = session;
    return session_id;
}

std::optional<MCPSession> MCPSessionManager::getSession(const std::string& session_id) {
    std::lock_guard<std::mutex> lock(sessions_mutex_);

    auto it = sessions_.find(session_id);
    if (it == sessions_.end()) {
        return std::nullopt;
    }

    if (isSessionExpired(it->second)) {
        sessions_.erase(it);
        return std::nullopt;
    }

    return it->second;
}

void MCPSessionManager::updateSessionActivity(const std::string& session_id) {
    std::lock_guard<std::mutex> lock(sessions_mutex_);

    auto it = sessions_.find(session_id);
    if (it != sessions_.end()) {
        it->second.last_activity = std::chrono::steady_clock::now();
    }
}

void MCPSessionManager::removeSession(const std::string& session_id) {
    std::lock_guard<std::mutex> lock(sessions_mutex_);
    sessions_.erase(session_id);
}

void MCPSessionManager::cleanupExpiredSessions() {
    std::lock_guard<std::mutex> lock(sessions_mutex_);

    for (auto it = sessions_.begin(); it != sessions_.end();) {
        it = isSessionExpired(it->second) ? sessions_.erase(it) : std::next(it);
    }
}

void MCPSessionManager::setSessionTimeout(std::chrono::milliseconds timeout) {
    std::lock_guard<std::mutex> lock(sessions_mutex_);
    session_timeout_ = timeout;
}

std::chrono::milliseconds MCPSessionManager::getSessionTimeout() const {
    std::lock_guard<std::mutex> lock(sessions_mutex_);
    return session_timeout_;
}

bool MCPSessionManager::isSessionValid(const std::string& session_id) const {
    std::lock_guard<std::mutex> lock(sessions_mutex_);

    auto it = sessions_.find(session_id);
    if (it == sessions_.end()) {
        return false;
    }

    if (isSessionExpired(it->second)) {
        return false;
    }

    return true;
}

size_t MCPSessionManager::getActiveSessionCount() const {
    std::lock_guard<std::mutex> lock(sessions_mutex_);
    return sessions_.size();
}

std::string MCPSessionManager::generateSessionId() const {
    // Generate a random session ID
    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_int_distribution<uint32_t> dis;

    uint32_t part1 = dis(gen);
    uint32_t part2 = dis(gen);
    uint32_t part3 = dis(gen);

    std::stringstream ss;
    ss << std::hex << std::setw(8) << std::setfill('0') << part1
       << std::hex << std::setw(8) << std::setfill('0') << part2
       << std::hex << std::setw(8) << std::setfill('0') << part3;

    return ss.str();
}

bool MCPSessionManager::isSessionExpired(const MCPSession& session) const {
    return (std::chrono::steady_clock::now() - session.last_activity) > session_timeout_;
}

bool MCPSessionManager::isSessionAuthenticated(const std::string& session_id) const {
    std::lock_guard<std::mutex> lock(sessions_mutex_);

    auto it = sessions_.find(session_id);
    if (it == sessions_.end()) {
        return false;
    }

    if (isSessionExpired(it->second)) {
        return false;
    }

    return it->second.isAuthenticated();
}

std::optional<MCPSession::AuthContext> MCPSessionManager::getAuthContext(
    const std::string& session_id) const {
    std::lock_guard<std::mutex> lock(sessions_mutex_);

    auto it = sessions_.find(session_id);
    if (it == sessions_.end()) {
        return std::nullopt;
    }

    if (isSessionExpired(it->second)) {
        return std::nullopt;
    }

    return it->second.auth_context;
}

} // namespace flapi
