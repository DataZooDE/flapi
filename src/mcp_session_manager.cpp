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
    shutdownSSE();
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

void MCPSessionManager::setSessionCapabilities(const std::string& session_id,
                                             const MCPClientCapabilities& caps) {
    std::lock_guard<std::mutex> lock(sessions_mutex_);
    auto it = sessions_.find(session_id);
    if (it != sessions_.end()) {
        it->second.client_capabilities = caps;
    }
}

bool MCPSessionManager::sessionSupportsMcpApp(const std::string& session_id) const {
    std::lock_guard<std::mutex> lock(sessions_mutex_);
    auto it = sessions_.find(session_id);
    if (it == sessions_.end()) {
        return false;
    }
    if (isSessionExpired(it->second)) {
        return false;
    }
    return it->second.client_capabilities.supports_mcp_app;
}

void MCPSessionManager::removeSession(const std::string& session_id) {
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        sessions_.erase(session_id);
    }
    closeSubscribersForSession(session_id);
}

void MCPSessionManager::cleanupExpiredSessions() {
    std::vector<std::string> expired_ids;
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);

        for (auto it = sessions_.begin(); it != sessions_.end();) {
            if (isSessionExpired(it->second)) {
                expired_ids.push_back(it->first);
                it = sessions_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (const auto& sid : expired_ids) {
        closeSubscribersForSession(sid);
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

std::string MCPSessionManager::formatSSEDataNotification(const std::string& method,
                                                         const std::string& params_json) {
    std::string escaped;
    escaped.reserve(method.size());
    for (unsigned char c : method) {
        switch (c) {
            case '"': escaped += "\\\""; break;
            case '\\': escaped += "\\\\"; break;
            case '\n': escaped += "\\n"; break;
            case '\r': escaped += "\\r"; break;
            case '\t': escaped += "\\t"; break;
            default:
                if (c >= 0x20) {
                    escaped += static_cast<char>(c);
                }
                break;
        }
    }
    std::string frame = "data: {\"jsonrpc\":\"2.0\",\"method\":\"" + escaped + "\"";
    if (!params_json.empty()) {
        frame += ",\"params\":" + params_json;
    }
    frame += "}\n\n";
    return frame;
}

MCPSessionManager::SSESubscriberId MCPSessionManager::subscribeSSE(
    const std::string& session_id,
    std::function<void()> on_wake,
    std::size_t max_queue_size) {
    std::lock_guard<std::mutex> lock(sse_mutex_);
    if (sse_shutting_down_) {
        return 0;
    }
    auto sub = std::make_shared<SSESubscriber>();
    sub->id = next_sse_id_++;
    sub->session_id = session_id;
    sub->max_queue_size = max_queue_size > 0 ? max_queue_size : kDefaultMaxSSEQueueSize;
    sub->on_wake = std::move(on_wake);
    sse_subscribers_.emplace(sub->id, sub);
    return sub->id;
}

void MCPSessionManager::unsubscribeSSE(SSESubscriberId id) {
    if (id == 0) {
        return;
    }
    std::shared_ptr<SSESubscriber> sub;
    {
        std::lock_guard<std::mutex> lock(sse_mutex_);
        auto it = sse_subscribers_.find(id);
        if (it == sse_subscribers_.end()) {
            return;
        }
        sub = std::move(it->second);
        sse_subscribers_.erase(it);
    }
    std::function<void()> wake;
    {
        std::lock_guard<std::mutex> slock(sub->mu);
        sub->closed = true;
        wake = std::move(sub->on_wake);
    }
    sub->cv.notify_all();
    if (wake) {
        wake();
    }
}

void MCPSessionManager::closeSubscribersForSession(const std::string& session_id) {
    if (session_id.empty()) {
        return;
    }
    std::vector<std::shared_ptr<SSESubscriber>> removed;
    {
        std::lock_guard<std::mutex> lock(sse_mutex_);
        for (auto it = sse_subscribers_.begin(); it != sse_subscribers_.end();) {
            if (it->second->session_id == session_id) {
                removed.push_back(std::move(it->second));
                it = sse_subscribers_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (const auto& sub : removed) {
        std::function<void()> wake;
        {
            std::lock_guard<std::mutex> slock(sub->mu);
            sub->closed = true;
            wake = std::move(sub->on_wake);
        }
        sub->cv.notify_all();
        if (wake) {
            wake();
        }
    }
}

bool MCPSessionManager::popSSEEvent(SSESubscriberId id, std::string& out_frame,
                                    std::chrono::milliseconds timeout) {
    std::shared_ptr<SSESubscriber> sub;
    {
        std::lock_guard<std::mutex> lock(sse_mutex_);
        auto it = sse_subscribers_.find(id);
        if (it == sse_subscribers_.end()) {
            return false;
        }
        sub = it->second;
    }
    std::unique_lock<std::mutex> slock(sub->mu);
    auto ready = [&] { return !sub->queue.empty() || sub->closed; };
    if (timeout > std::chrono::milliseconds::zero()) {
        sub->cv.wait_for(slock, timeout, ready);
    }
    if (sub->queue.empty()) {
        return false;
    }
    out_frame = std::move(sub->queue.front());
    sub->queue.pop_front();
    return true;
}

std::optional<std::string> MCPSessionManager::tryPopSSEEvent(SSESubscriberId id) {
    std::string frame;
    if (popSSEEvent(id, frame, std::chrono::milliseconds::zero())) {
        return frame;
    }
    return std::nullopt;
}

bool MCPSessionManager::isSSESubscriberClosed(SSESubscriberId id) const {
    std::shared_ptr<SSESubscriber> sub;
    {
        std::lock_guard<std::mutex> lock(sse_mutex_);
        auto it = sse_subscribers_.find(id);
        if (it == sse_subscribers_.end()) {
            return true;
        }
        sub = it->second;
    }
    std::lock_guard<std::mutex> slock(sub->mu);
    return sub->closed;
}

std::size_t MCPSessionManager::getSSESubscriberCount() const {
    std::lock_guard<std::mutex> lock(sse_mutex_);
    return sse_subscribers_.size();
}

std::size_t MCPSessionManager::pushFrameToSubscribers(
    const std::string& frame,
    const std::optional<std::string>& only_session_id,
    bool skip_if_nonempty) {
    std::vector<std::shared_ptr<SSESubscriber>> targets;
    {
        std::lock_guard<std::mutex> lock(sse_mutex_);
        if (sse_shutting_down_) {
            return 0;
        }
        targets.reserve(sse_subscribers_.size());
        for (const auto& [id, sub] : sse_subscribers_) {
            if (!only_session_id || sub->session_id == *only_session_id) {
                targets.push_back(sub);
            }
        }
    }
    std::size_t queued = 0;
    for (const auto& sub : targets) {
        std::function<void()> wake;
        bool pushed = false;
        {
            std::lock_guard<std::mutex> slock(sub->mu);
            if (!sub->closed && !(skip_if_nonempty && !sub->queue.empty())) {
                if (sub->queue.size() >= sub->max_queue_size) {
                    sub->queue.pop_front();
                }
                sub->queue.push_back(frame);
                wake = sub->on_wake;
                pushed = true;
            }
        }
        if (pushed) {
            ++queued;
            sub->cv.notify_all();
            if (wake) {
                wake();
            }
        }
    }
    return queued;
}

std::size_t MCPSessionManager::broadcastSSENotification(const std::string& method,
                                                        const std::string& params_json) {
    return pushFrameToSubscribers(
        formatSSEDataNotification(method, params_json), std::nullopt, /*skip_if_nonempty=*/false);
}

std::size_t MCPSessionManager::sendSSENotificationToSession(const std::string& session_id,
                                                            const std::string& method,
                                                            const std::string& params_json) {
    return pushFrameToSubscribers(
        formatSSEDataNotification(method, params_json), session_id, /*skip_if_nonempty=*/false);
}

std::size_t MCPSessionManager::broadcastSSEKeepAlive() {
    return pushFrameToSubscribers(": keepalive\n\n", std::nullopt, /*skip_if_nonempty=*/true);
}

void MCPSessionManager::shutdownSSE() {
    std::vector<std::shared_ptr<SSESubscriber>> all;
    {
        std::lock_guard<std::mutex> lock(sse_mutex_);
        sse_shutting_down_ = true;
        all.reserve(sse_subscribers_.size());
        for (auto& [id, sub] : sse_subscribers_) {
            all.push_back(std::move(sub));
        }
        sse_subscribers_.clear();
    }
    for (const auto& sub : all) {
        std::function<void()> wake;
        {
            std::lock_guard<std::mutex> slock(sub->mu);
            sub->closed = true;
            wake = std::move(sub->on_wake);
        }
        sub->cv.notify_all();
        if (wake) {
            wake();
        }
    }
}

void MCPSessionManager::setSSEKeepAliveInterval(std::chrono::milliseconds interval) {
    std::lock_guard<std::mutex> lock(sse_mutex_);
    sse_keepalive_interval_ = interval;
}

std::chrono::milliseconds MCPSessionManager::getSSEKeepAliveInterval() const {
    std::lock_guard<std::mutex> lock(sse_mutex_);
    return sse_keepalive_interval_;
}

} // namespace flapi
