#ifndef QUANTXCORE_UTILS_HTTPS_TRANSPORT_HPP
#define QUANTXCORE_UTILS_HTTPS_TRANSPORT_HPP

#include "QuantXCore/utils/HttpRetryPolicy.hpp"
#include "QuantXCore/utils/HttpTimeoutConfig.hpp"
#include "QuantXCore/utils/TlsUtils.hpp"

#include <boost/asio/connect.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/ssl/error.hpp>
#include <boost/asio/ssl/stream.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/version.hpp>

#include <openssl/err.h>
#include <openssl/ssl.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <concepts>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <iterator>
#include <list>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace QuantXCore::utils {

/// Machine-readable transport error classification shared by Binance REST and OMS clients.
enum class HttpsErrorCode {
    TimeoutError,
    CancelledError,
    TlsError,
    NetworkError,
};

[[nodiscard]] constexpr std::string_view to_string(HttpsErrorCode code) noexcept {
    switch (code) {
        case HttpsErrorCode::TimeoutError:
            return "TimeoutError";
        case HttpsErrorCode::CancelledError:
            return "CancelledError";
        case HttpsErrorCode::TlsError:
            return "TlsError";
        case HttpsErrorCode::NetworkError:
            return "NetworkError";
    }
    return "Unknown";
}

/// Structured transport error from `execute_https_request`.
struct HttpsError {
    HttpsErrorCode code{HttpsErrorCode::NetworkError};
    HttpRequestPhase phase{HttpRequestPhase::Init};
    std::string message;

    [[nodiscard]] bool operator==(const HttpsError&) const = default;
};

/// Successful HTTP response (any HTTP status code; callers classify non-200 status as HttpError).
struct HttpsResponse {
    unsigned int status{0};
    std::string body;
    std::int64_t received_time_ms{0};
    std::vector<std::pair<std::string, std::string>> headers{};
};

/// Returns true iff a transport-level `HttpsError` is eligible for retry on read-only requests.
/// Never retries Init-phase failures, TLS errors, or cancellations.
[[nodiscard]] constexpr bool is_retryable_transport_error(const HttpsError& err) noexcept {
    if (err.phase == HttpRequestPhase::Init) {
        return false;
    }
    switch (err.code) {
        case HttpsErrorCode::TimeoutError:
        case HttpsErrorCode::NetworkError:
            return true;
        case HttpsErrorCode::CancelledError:
        case HttpsErrorCode::TlsError:
            return false;
    }
    return false;
}

/// Signature for pluggable synchronous DNS resolution executed inside `DnsResolverService` workers.
using DnsResolveFn = std::function<boost::system::error_code(
    const std::string& host,
    const std::string& port,
    std::vector<boost::asio::ip::tcp::endpoint>& out_endpoints)>;

namespace detail {

[[nodiscard]] inline boost::system::error_code default_system_dns_resolve(
    const std::string& host,
    const std::string& port,
    std::vector<boost::asio::ip::tcp::endpoint>& out_endpoints) {
    boost::asio::io_context worker_ioc;
    boost::asio::ip::tcp::resolver resolver(worker_ioc);
    boost::system::error_code ec;
    const auto results = resolver.resolve(host, port, ec);
    if (ec) {
        return ec;
    }
    out_endpoints.clear();
    for (const auto& entry : results) {
        out_endpoints.push_back(entry.endpoint());
    }
    if (out_endpoints.empty()) {
        return boost::asio::error::host_not_found;
    }
    return {};
}

[[nodiscard]] inline bool try_resolve_numeric_endpoint(
    std::string_view host,
    std::string_view port,
    boost::asio::ip::tcp::endpoint& out_endpoint) {
    if (host.empty() || port.empty()) {
        return false;
    }

    if (host.size() >= 2 && host.front() == '[' && host.back() == ']') {
        host.remove_prefix(1);
        host.remove_suffix(1);
    }

    std::uint16_t numeric_port = 0;
    const char* const p_begin = port.data();
    const char* const p_end = p_begin + port.size();
    const auto [ptr, pec] = std::from_chars(p_begin, p_end, numeric_port);
    if (pec != std::errc{} || ptr != p_end || numeric_port == 0U) {
        return false;
    }

    boost::system::error_code aec;
    const auto addr = boost::asio::ip::make_address(std::string(host), aec);
    if (aec) {
        return false;
    }

    out_endpoint = boost::asio::ip::tcp::endpoint(addr, numeric_port);
    return true;
}

} // namespace detail

class DnsResolveJob;

namespace detail {

using DnsPostFn = std::function<void(boost::asio::io_context&, std::function<void()>)>;
using DnsBeforeQueueInsertFn = std::function<void()>;

struct DnsQueueState {
    std::mutex mu;
    std::condition_variable cv;
    bool stopping{false};
    std::list<std::shared_ptr<DnsResolveJob>> queue;
};

} // namespace detail

/// Cancellable handle for a single DNS lookup submitted to `DnsResolverService`.
///
/// Calling `abandon()` immediately detaches the caller's `io_context`, releases
/// its work guard so the caller's `io_context::run()` can exit promptly on timeout
/// or cancellation without waiting for an in-flight OS `getaddrinfo()` call, and
/// eagerly unlinks a still-queued job from `DnsResolverService` in O(1) time.
class DnsResolveJob {
public:
    using CompletionFn =
        std::function<void(boost::system::error_code, std::vector<boost::asio::ip::tcp::endpoint>)>;

    DnsResolveJob(boost::asio::io_context& caller_ioc,
                  std::string host,
                  std::string port,
                  CompletionFn on_complete)
        : host_(std::move(host)),
          port_(std::move(port)),
          caller_ioc_(&caller_ioc),
          on_complete_(std::move(on_complete)),
          work_guard_(boost::asio::make_work_guard(caller_ioc)) {}

    [[nodiscard]] const std::string& host() const noexcept { return host_; }
    [[nodiscard]] const std::string& port() const noexcept { return port_; }

    [[nodiscard]] bool is_abandoned() const noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        return abandoned_;
    }

    /// Thread-safe: detaches caller_ioc, eagerly unlinks this job from the pending queue if it
    /// has not yet been dequeued, and then releases its work guard and callback strictly outside
    /// all locks and after all accesses to `this` have finished.
    void abandon() noexcept {
        std::optional<boost::asio::executor_work_guard<boost::asio::io_context::executor_type>> wg;
        CompletionFn cb;
        std::weak_ptr<detail::DnsQueueState> state_weak;
        {
            std::lock_guard<std::mutex> lock(mu_);
            abandoned_ = true;
            caller_ioc_ = nullptr;
            cb = std::move(on_complete_);
            on_complete_ = nullptr;
            if (work_guard_.has_value()) {
                wg.emplace(std::move(*work_guard_));
                work_guard_.reset();
            }
            state_weak = queue_state_;
        }

        if (auto state = state_weak.lock()) {
            std::shared_ptr<DnsResolveJob> removed_job;
            {
                std::lock_guard<std::mutex> queue_lock(state->mu);
                if (queued_) {
                    removed_job = std::move(*queue_it_);
                    state->queue.erase(queue_it_);
                    queued_ = false;
                    queue_it_ = {};
                }
            }
        }

        cb = nullptr;
        wg.reset();
    }

    /// Invoked by a resolver worker thread or shutdown path upon completion.
    /// Holds `mu_` across `boost::asio::post` so `caller_ioc_` cannot be destroyed
    /// concurrently by `abandon()` while posting, while ensuring any fallback work-guard
    /// release and callback destruction on post/allocation failure execute outside `mu_`.
    void complete(boost::system::error_code ec,
                  std::vector<boost::asio::ip::tcp::endpoint> endpoints) noexcept {
        std::optional<boost::asio::executor_work_guard<boost::asio::io_context::executor_type>>
            fallback_wg;
        CompletionFn fallback_cb;
        std::shared_ptr<PostedCompletionState> posted;
        try {
            posted = std::make_shared<PostedCompletionState>();
        } catch (...) {
            // Handled cleanly below via fallback_wg / fallback_cb outside mu_.
        }

        {
            std::lock_guard<std::mutex> lock(mu_);
            if (abandoned_ || caller_ioc_ == nullptr) {
                return;
            }
            auto* const ioc = caller_ioc_;
            caller_ioc_ = nullptr;

            if (!on_complete_) {
                if (work_guard_.has_value()) {
                    fallback_wg.emplace(std::move(*work_guard_));
                    work_guard_.reset();
                }
                return;
            }

            if (!posted) {
                fallback_cb = std::move(on_complete_);
                on_complete_ = nullptr;
                if (work_guard_.has_value()) {
                    fallback_wg.emplace(std::move(*work_guard_));
                    work_guard_.reset();
                }
                return;
            }

            posted->cb = std::move(on_complete_);
            posted->ec = ec;
            posted->endpoints = std::move(endpoints);
            if (work_guard_.has_value()) {
                posted->wg.emplace(std::move(*work_guard_));
                work_guard_.reset();
            }
            on_complete_ = nullptr;

            try {
                auto task = [state = posted]() mutable {
                    auto wg = std::move(state->wg);
                    auto cb = std::move(state->cb);
                    auto res_ec = state->ec;
                    auto eps = std::move(state->endpoints);
                    state.reset();
                    wg.reset();
                    if (cb) {
                        cb(res_ec, std::move(eps));
                    }
                };
                if (post_fn_) {
                    post_fn_(*ioc, std::move(task));
                } else {
                    boost::asio::post(*ioc, std::move(task));
                }
            } catch (...) {
                // Do not invoke `cb` synchronously from a worker or shutdown thread.
                // `posted` retains ownership of `cb` and `wg` until after `mu_` is released
                // below, so releasing `wg` allows an idle direct caller's `io_context::run()`
                // to exit cleanly without destroying `cb` while holding `mu_`;
                // `HttpsSyncSession` keeps its armed DNS phase timer and remains bounded by
                // `dns_timeout`.
            }
        }

        posted.reset();
        fallback_cb = nullptr;
        fallback_wg.reset();
    }

private:
    friend class DnsResolverService;

    struct PostedCompletionState {
        std::optional<boost::asio::executor_work_guard<boost::asio::io_context::executor_type>> wg;
        boost::system::error_code ec;
        std::vector<boost::asio::ip::tcp::endpoint> endpoints;
        CompletionFn cb;
    };

    void attach_to_queue_locked(
        const std::shared_ptr<detail::DnsQueueState>& state,
        std::list<std::shared_ptr<DnsResolveJob>>::iterator it) noexcept {
        queue_state_ = state;
        queue_it_ = it;
        queued_ = true;
    }

    void detach_from_queue_locked() noexcept {
        queued_ = false;
        queue_it_ = {};
    }

    void set_post_fn_for_test_locked(detail::DnsPostFn post_fn) noexcept {
        post_fn_ = std::move(post_fn);
    }

    std::string host_;
    std::string port_;

    mutable std::mutex mu_;
    bool abandoned_{false};
    boost::asio::io_context* caller_ioc_{nullptr};
    CompletionFn on_complete_;
    std::optional<boost::asio::executor_work_guard<boost::asio::io_context::executor_type>>
        work_guard_;

    // Set once before publication; never mutated thereafter.
    std::weak_ptr<detail::DnsQueueState> queue_state_;
    detail::DnsPostFn post_fn_;
    // Protected exclusively by `state->mu`.
    bool queued_{false};
    std::list<std::shared_ptr<DnsResolveJob>>::iterator queue_it_{};
};

class DnsResolverService;

namespace detail {

using DnsWorkerSpawnFn = std::function<std::thread(std::function<void()>)>;

struct DnsResolverTestOptions {
    std::size_t worker_count{4};
    std::size_t max_queue_size{64};
    DnsResolveFn custom_resolve_fn{nullptr};
    DnsWorkerSpawnFn worker_spawn_fn{nullptr};
    std::chrono::milliseconds worker_spawn_retry_cooldown{std::chrono::milliseconds{1000}};
    DnsPostFn post_fn{nullptr};
    DnsBeforeQueueInsertFn before_queue_insert_fn{nullptr};
};

[[nodiscard]] inline std::unique_ptr<DnsResolverService> make_dns_resolver_service_for_test(
    DnsResolverTestOptions options);

[[nodiscard]] inline std::size_t dns_resolver_pending_queue_size_for_test(
    const DnsResolverService& service) noexcept;

} // namespace detail

/// Bounded fixed-size worker pool for asynchronous DNS resolution.
///
/// Guarantees:
/// - Per-request DNS timeouts and cancellations return promptly via `DnsResolveJob::abandon()`
///   without blocking on per-request `io_context` teardown.
/// - Calling `DnsResolveJob::abandon()` immediately unlinks a still-queued job from the pending
///   queue in O(1) time so it no longer counts toward `max_queue_size_`.
/// - Fixed worker count (`worker_count`) and bounded pending queue (`max_queue_size`);
///   no detached threads and no unbounded thread growth.
/// - Workers are lazily started on first non-numeric lookup and cleanly joined on destruction.
///
/// Lifetime and ownership contract:
/// - Callers must ensure this `DnsResolverService` outlives all concurrent `submit()` and
///   `shutdown()` calls (`DnsResolverService` retains external ownership for concurrent
///   `submit()` and `shutdown()` calls while only internal `detail::DnsQueueState` is shared
///   via `std::shared_ptr`/`std::weak_ptr` for safe post-destruction `DnsResolveJob::abandon()`).
/// - Concurrent `submit()` and `shutdown()` are supported while the service is kept alive
///   externally, with deterministic linearization outcomes: `submit()` returns `nullptr` and
///   posts `operation_aborted` if linearized after `stopping`, returns `nullptr` and posts
///   `try_again` if linearized while full before `stopping`, or enqueues a job that subsequently
///   completes with the resolve result, `operation_aborted`, or is abandoned.
/// - External `shutdown()` calls serialize so no external caller returns before all worker
///   threads have been joined.
/// - Calling `shutdown()` from one of this service's own worker threads (worker-initiated
///   shutdown) transitions the service to stopping and aborts queued jobs without joining
///   workers, preventing self-join deadlocks. Because worker-initiated `shutdown()` does NOT
///   join workers, an external thread must still perform `shutdown()` (or destroy the service
///   on an external thread) to join all workers.
/// - Destruction (`~DnsResolverService()`) must NEVER execute on one of this service's own
///   worker threads; doing so skips worker joining and invokes `std::terminate()` when
///   joinable `std::thread` handles are destroyed.
///
/// OS limitation:
/// - Underlying POSIX `getaddrinfo()` is not interruptible mid-syscall without an external
///   async DNS library (e.g. c-ares). An abandoned in-flight OS lookup continues occupying its
///   worker slot until `getaddrinfo()` returns, and `~DnsResolverService()` joins its workers.
class DnsResolverService {
public:
    static constexpr std::size_t kDefaultWorkerCount = 4;
    static constexpr std::size_t kDefaultMaxQueueSize = 64;
    static constexpr std::chrono::milliseconds kDefaultWorkerSpawnRetryCooldown{1000};

    explicit DnsResolverService(std::size_t worker_count = kDefaultWorkerCount,
                                std::size_t max_queue_size = kDefaultMaxQueueSize,
                                DnsResolveFn custom_resolve_fn = nullptr)
        : worker_count_(std::max<std::size_t>(1, worker_count)),
          max_queue_size_(std::max<std::size_t>(1, max_queue_size)),
          has_custom_resolver_(static_cast<bool>(custom_resolve_fn)),
          resolve_fn_(custom_resolve_fn ? std::move(custom_resolve_fn)
                                        : DnsResolveFn(&detail::default_system_dns_resolve)) {}

    ~DnsResolverService() { shutdown(); }

    DnsResolverService(const DnsResolverService&) = delete;
    DnsResolverService& operator=(const DnsResolverService&) = delete;

    [[nodiscard]] bool has_custom_resolver() const noexcept { return has_custom_resolver_; }

    [[nodiscard]] std::shared_ptr<DnsResolveJob> submit(
        boost::asio::io_context& caller_ioc,
        std::string host,
        std::string port,
        DnsResolveJob::CompletionFn on_complete) {
        std::shared_ptr<DnsResolveJob> job;
        boost::system::error_code rejected_ec;
        {
            std::lock_guard<std::mutex> lock(state_->mu);
            if (state_->stopping || state_->queue.size() >= max_queue_size_) {
                rejected_ec = state_->stopping ? boost::asio::error::operation_aborted
                                               : boost::asio::error::try_again;
            } else {
                ensure_workers_started_locked();
                job = std::make_shared<DnsResolveJob>(
                    caller_ioc, std::move(host), std::move(port), std::move(on_complete));
                if (post_fn_) {
                    job->set_post_fn_for_test_locked(post_fn_);
                }
                if (before_queue_insert_fn_) {
                    before_queue_insert_fn_();
                }
                state_->queue.push_back(job);
                job->attach_to_queue_locked(state_, std::prev(state_->queue.end()));
            }
        }
        if (rejected_ec) {
            if (on_complete) {
                auto task = [cb = std::move(on_complete), ec = rejected_ec]() mutable {
                    cb(ec, {});
                };
                if (post_fn_) {
                    post_fn_(caller_ioc, std::move(task));
                } else {
                    boost::asio::post(caller_ioc, std::move(task));
                }
            }
            return nullptr;
        }
        state_->cv.notify_one();
        return job;
    }

    /// Transitions the service to stopping and aborts all queued (not yet running) jobs with
    /// `operation_aborted`.
    ///
    /// - External callers serialize on `join_mu_` and do not return until all worker threads
    ///   have been joined.
    /// - If called from one of this service's own worker threads, only sets `state_->stopping = true`
    ///   and aborts queued jobs without joining; an external thread must still call `shutdown()`
    ///   (or destroy the service on an external thread) to join all workers.
    void shutdown() noexcept {
        if (current_worker_service() == this) {
            std::list<std::shared_ptr<DnsResolveJob>> aborted_jobs;
            {
                std::lock_guard<std::mutex> lock(state_->mu);
                state_->stopping = true;
                for (const auto& job : state_->queue) {
                    if (job) {
                        job->detach_from_queue_locked();
                    }
                }
                aborted_jobs.swap(state_->queue);
            }
            state_->cv.notify_all();
            for (const auto& job : aborted_jobs) {
                if (job) {
                    job->complete(boost::asio::error::operation_aborted, {});
                }
            }
            return;
        }

        // Lock hierarchy: `join_mu_` before `state_->mu`. External callers serialize here
        // so no external caller returns before all workers have been joined.
        std::lock_guard<std::mutex> join_lock(join_mu_);
        std::vector<std::thread> to_join;
        std::list<std::shared_ptr<DnsResolveJob>> aborted_jobs;
        {
            std::lock_guard<std::mutex> lock(state_->mu);
            state_->stopping = true;
            for (const auto& job : state_->queue) {
                if (job) {
                    job->detach_from_queue_locked();
                }
            }
            aborted_jobs.swap(state_->queue);
            to_join.swap(workers_);
        }
        state_->cv.notify_all();
        for (const auto& job : aborted_jobs) {
            if (job) {
                job->complete(boost::asio::error::operation_aborted, {});
            }
        }
        aborted_jobs.clear();
        for (auto& w : to_join) {
            if (w.joinable()) {
                w.join();
            }
        }
    }

private:
    struct TestConstructorTag {};

    DnsResolverService(TestConstructorTag, detail::DnsResolverTestOptions options)
        : worker_count_(std::max<std::size_t>(1, options.worker_count)),
          max_queue_size_(std::max<std::size_t>(1, options.max_queue_size)),
          has_custom_resolver_(static_cast<bool>(options.custom_resolve_fn)),
          resolve_fn_(options.custom_resolve_fn
                          ? std::move(options.custom_resolve_fn)
                          : DnsResolveFn(&detail::default_system_dns_resolve)),
          worker_spawn_fn_(std::move(options.worker_spawn_fn)),
          worker_spawn_retry_cooldown_(
              std::max(std::chrono::milliseconds::zero(),
                       options.worker_spawn_retry_cooldown)),
          post_fn_(std::move(options.post_fn)),
          before_queue_insert_fn_(std::move(options.before_queue_insert_fn)) {}

    friend std::unique_ptr<DnsResolverService> detail::make_dns_resolver_service_for_test(
        detail::DnsResolverTestOptions options);
    friend std::size_t detail::dns_resolver_pending_queue_size_for_test(
        const DnsResolverService& service) noexcept;

    static const DnsResolverService*& current_worker_service() noexcept {
        thread_local const DnsResolverService* active = nullptr;
        return active;
    }

    struct WorkerIdentityGuard {
        const DnsResolverService* previous;

        explicit WorkerIdentityGuard(const DnsResolverService* current) noexcept
            : previous(current_worker_service()) {
            current_worker_service() = current;
        }

        ~WorkerIdentityGuard() noexcept {
            current_worker_service() = previous;
        }

        WorkerIdentityGuard(const WorkerIdentityGuard&) = delete;
        WorkerIdentityGuard& operator=(const WorkerIdentityGuard&) = delete;
    };

    void ensure_workers_started_locked() {
        if (workers_.size() >= worker_count_) {
            return;
        }

        if (!workers_.empty() && last_worker_spawn_failure_.has_value()) {
            const auto elapsed = std::chrono::steady_clock::now() - *last_worker_spawn_failure_;
            if (elapsed < worker_spawn_retry_cooldown_) {
                return;
            }
        }

        workers_.reserve(worker_count_);
        while (workers_.size() < worker_count_) {
            try {
                if (worker_spawn_fn_) {
                    workers_.push_back(worker_spawn_fn_([this] { worker_loop(); }));
                } else {
                    workers_.emplace_back([this] { worker_loop(); });
                }
            } catch (const std::system_error&) {
                if (workers_.empty()) {
                    throw;
                }
                last_worker_spawn_failure_ = std::chrono::steady_clock::now();
                return;
            }
        }
        last_worker_spawn_failure_.reset();
    }

    void worker_loop() {
        WorkerIdentityGuard identity_guard(this);
        while (true) {
            std::shared_ptr<DnsResolveJob> job;
            {
                std::unique_lock<std::mutex> lock(state_->mu);
                state_->cv.wait(
                    lock, [this] { return state_->stopping || !state_->queue.empty(); });
                if (state_->stopping && state_->queue.empty()) {
                    return;
                }
                job = std::move(state_->queue.front());
                if (job) {
                    job->detach_from_queue_locked();
                }
                state_->queue.pop_front();
            }

            if (!job || job->is_abandoned()) {
                continue;
            }

            std::vector<boost::asio::ip::tcp::endpoint> endpoints;
            boost::system::error_code ec;
            try {
                ec = resolve_fn_(job->host(), job->port(), endpoints);
            } catch (...) {
                endpoints.clear();
                ec = boost::asio::error::fault;
            }
            job->complete(ec, std::move(endpoints));
        }
    }

    std::size_t worker_count_;
    std::size_t max_queue_size_;
    bool has_custom_resolver_{false};
    DnsResolveFn resolve_fn_;
    detail::DnsWorkerSpawnFn worker_spawn_fn_;
    std::chrono::steady_clock::duration worker_spawn_retry_cooldown_{
        kDefaultWorkerSpawnRetryCooldown};
    detail::DnsPostFn post_fn_;
    detail::DnsBeforeQueueInsertFn before_queue_insert_fn_;

    // Lock hierarchy: `join_mu_` before `state_->mu`. Workers and `submit()` never acquire `join_mu_`.
    std::mutex join_mu_;
    std::shared_ptr<detail::DnsQueueState> state_{std::make_shared<detail::DnsQueueState>()};
    std::optional<std::chrono::steady_clock::time_point> last_worker_spawn_failure_;
    std::vector<std::thread> workers_;
};

namespace detail {

[[nodiscard]] inline std::unique_ptr<DnsResolverService> make_dns_resolver_service_for_test(
    DnsResolverTestOptions options) {
    return std::unique_ptr<DnsResolverService>(
        new DnsResolverService(DnsResolverService::TestConstructorTag{}, std::move(options)));
}

[[nodiscard]] inline std::size_t dns_resolver_pending_queue_size_for_test(
    const DnsResolverService& service) noexcept {
    std::lock_guard<std::mutex> lock(service.state_->mu);
    return service.state_->queue.size();
}

} // namespace detail

/// Process-scoped fallback bounded DNS resolver service for direct `execute_https_request()`
/// calls that do not supply a client-scoped `DnsResolverService`.
[[nodiscard]] inline DnsResolverService& default_dns_resolver_service() {
    static DnsResolverService service;
    return service;
}

/// Internal deterministic hooks for offline timeout/cancellation/race unit tests.
/// All fields are empty/false in production.
struct HttpsTransportTestHooks {
    std::optional<std::chrono::milliseconds> simulated_dns_delay{std::nullopt};
    std::optional<std::chrono::milliseconds> simulated_connect_delay{std::nullopt};
    std::shared_ptr<DnsResolverService> custom_dns_resolver{nullptr};
    bool force_timeout_before_dns_completion{false};
    bool force_timeout_before_connect_completion{false};
    bool force_timeout_before_handshake_completion{false};
};

/// Parameters for a single synchronous-over-async HTTPS request.
struct HttpsRequest {
    boost::beast::http::verb method{boost::beast::http::verb::get};
    std::string connect_host;
    std::string connect_port;
    std::string tls_host;
    std::string host_header;
    std::string target;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    HttpTimeoutConfig timeouts{};
    HttpsTransportTestHooks test_hooks{};
};

/// Result of `execute_https_request`.
using HttpsResult = std::variant<HttpsResponse, HttpsError>;

/// Classifies whether a Boost.Asio / Boost.Beast error code represents a TLS/certificate/SSL
/// protocol failure rather than an underlying TCP/transport closure or I/O error.
[[nodiscard]] inline bool is_tls_error_code(const boost::beast::error_code& ec) noexcept {
    if (ec.category() == boost::asio::error::get_ssl_category()) {
#ifdef SSL_R_UNEXPECTED_EOF_WHILE_READING
        const auto packed = static_cast<unsigned long>(ec.value());
        if (ERR_GET_LIB(packed) == ERR_LIB_SSL &&
            ERR_GET_REASON(packed) == SSL_R_UNEXPECTED_EOF_WHILE_READING) {
            return false;
        }
#endif
        return true;
    }
    if (ec.category() == boost::asio::ssl::error::get_stream_category()) {
        return ec != boost::asio::ssl::error::stream_truncated &&
               ec != boost::asio::ssl::error::unspecified_system_error;
    }
    return false;
}

namespace detail {

class CancelSlot : public std::enable_shared_from_this<CancelSlot> {
public:
    CancelSlot(boost::asio::io_context& ioc, std::function<void()> on_io_thread_cancel)
        : ioc_(&ioc), on_io_thread_cancel_(std::move(on_io_thread_cancel)) {}

    /// Thread-safe: may be called from any thread (e.g. std::stop_callback or cancel_all()).
    void request_cancel() noexcept {
        cancel_requested_.store(true, std::memory_order_release);
        std::lock_guard<std::mutex> lock(mu_);
        if (!active_ || ioc_ == nullptr) {
            return;
        }
        try {
            boost::asio::post(*ioc_, [self = shared_from_this()] {
                self->invoke_on_io_thread();
            });
        } catch (...) {
            // Best-effort post; cancel_requested_ flag is already set.
        }
    }

    [[nodiscard]] bool is_cancel_requested() const noexcept {
        return cancel_requested_.load(std::memory_order_acquire);
    }

    /// Must be called on the requesting thread after ioc.run() returns and before
    /// destroying the session or io_context.
    void deactivate() noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        active_ = false;
        ioc_ = nullptr;
        on_io_thread_cancel_ = nullptr;
    }

private:
    void invoke_on_io_thread() noexcept {
        std::function<void()> callback;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (!active_ || !on_io_thread_cancel_) {
                return;
            }
            callback = on_io_thread_cancel_;
        }
        if (callback) {
            callback();
        }
    }

    std::mutex mu_;
    bool active_{true};
    std::atomic<bool> cancel_requested_{false};
    boost::asio::io_context* ioc_{nullptr};
    std::function<void()> on_io_thread_cancel_;
};

/// Operation-scoped cancellation state shared across all HTTP attempts and retry delays
/// of a single logical request.
class OperationCancelState {
public:
    void request_cancel() noexcept {
        std::shared_ptr<CancelSlot> slot_to_cancel;
        {
            std::lock_guard<std::mutex> lock(mu_);
            cancelled_.store(true, std::memory_order_release);
            slot_to_cancel = active_slot_;
        }
        cv_.notify_all();
        if (slot_to_cancel) {
            slot_to_cancel->request_cancel();
        }
    }

    [[nodiscard]] bool is_cancelled() const noexcept {
        return cancelled_.load(std::memory_order_acquire);
    }

    void attach_slot(std::shared_ptr<CancelSlot> slot) noexcept {
        bool already_cancelled = false;
        {
            std::lock_guard<std::mutex> lock(mu_);
            active_slot_ = slot;
            already_cancelled = cancelled_.load(std::memory_order_acquire);
        }
        if (already_cancelled && slot) {
            slot->request_cancel();
        }
    }

    void detach_slot() noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        active_slot_.reset();
    }

    /// Waits up to `delay`, waking immediately if cancelled.
    /// Returns true iff the full delay elapsed without cancellation.
    [[nodiscard]] bool wait_for(std::chrono::milliseconds delay) noexcept {
        if (delay <= std::chrono::milliseconds::zero()) {
            return !is_cancelled();
        }
        std::unique_lock<std::mutex> lock(mu_);
        const bool was_cancelled = cv_.wait_for(
            lock, delay, [this] { return cancelled_.load(std::memory_order_acquire); });
        return !was_cancelled;
    }

private:
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::atomic<bool> cancelled_{false};
    std::shared_ptr<CancelSlot> active_slot_;
};

} // namespace detail

/// Thread-safe registry of currently in-flight HTTPS operations for a client instance.
///
/// Calling `cancel_all()` cancels all currently active operations (both in-flight attempts
/// and retry delays) without affecting subsequent operations started after `cancel_all()` returns.
/// Calling `shutdown_and_drain()` (also invoked by `~HttpCancellationRegistry()`) closes the
/// registry, cancels all active operations, and blocks until all active registrations finish.
class HttpCancellationRegistry {
public:
    class Registration {
    public:
        Registration(HttpCancellationRegistry* registry,
                     std::shared_ptr<detail::OperationCancelState> state)
            : registry_(registry), state_(std::move(state)) {
            if (registry_ != nullptr && state_ != nullptr) {
                if (!registry_->register_state(state_)) {
                    registry_ = nullptr;
                    state_->request_cancel();
                }
            }
        }

        ~Registration() {
            if (registry_ != nullptr && state_ != nullptr) {
                registry_->remove(state_);
            }
        }

        Registration(const Registration&) = delete;
        Registration& operator=(const Registration&) = delete;

    private:
        HttpCancellationRegistry* registry_{nullptr};
        std::shared_ptr<detail::OperationCancelState> state_;
    };

    HttpCancellationRegistry() = default;
    ~HttpCancellationRegistry() noexcept { shutdown_and_drain(); }

    HttpCancellationRegistry(const HttpCancellationRegistry&) = delete;
    HttpCancellationRegistry& operator=(const HttpCancellationRegistry&) = delete;
    HttpCancellationRegistry(HttpCancellationRegistry&&) = delete;
    HttpCancellationRegistry& operator=(HttpCancellationRegistry&&) = delete;

    void cancel_all() noexcept {
        std::vector<std::shared_ptr<detail::OperationCancelState>> snapshot;
        bool copied = false;
        {
            std::lock_guard<std::mutex> lock(mu_);
            try {
                snapshot = active_states_;
                copied = true;
            } catch (...) {
                // OOM fallback: cancel in-place under mu_.
                // Lock order is strictly a DAG:
                // HttpCancellationRegistry::mu_ -> OperationCancelState::mu_ -> CancelSlot::mu_
                // -> Asio io_context scheduler mutex.
                for (const auto& state : active_states_) {
                    if (state) {
                        state->request_cancel();
                    }
                }
            }
        }
        if (copied) {
            for (const auto& state : snapshot) {
                if (state) {
                    state->request_cancel();
                }
            }
        }
    }

    /// Closes the registry against new registrations, cancels all currently active operations,
    /// and blocks until every active `Registration` has been destroyed.
    ///
    /// Precondition: must NOT be called from a thread currently holding an active `Registration`
    /// on this registry (doing so would deadlock waiting for its own unregistration).
    /// Idempotent and safe under concurrent `shutdown_and_drain()`, `cancel_all()`,
    /// `register_state()`, and `remove()`.
    void shutdown_and_drain() noexcept {
        std::vector<std::shared_ptr<detail::OperationCancelState>> snapshot;
        bool copied = false;
        {
            std::lock_guard<std::mutex> lock(mu_);
            closed_ = true;
            try {
                snapshot = active_states_;
                copied = true;
            } catch (...) {
                // OOM fallback: cancel in-place under mu_.
                // Lock order is strictly a DAG:
                // HttpCancellationRegistry::mu_ -> OperationCancelState::mu_ -> CancelSlot::mu_
                // -> Asio io_context scheduler mutex.
                for (const auto& state : active_states_) {
                    if (state) {
                        state->request_cancel();
                    }
                }
            }
        }
        if (copied) {
            for (const auto& state : snapshot) {
                if (state) {
                    state->request_cancel();
                }
            }
            snapshot.clear();
        }

        std::unique_lock<std::mutex> lock(mu_);
        drain_cv_.wait(lock, [this] { return active_states_.empty(); });
    }

private:
    [[nodiscard]] bool register_state(const std::shared_ptr<detail::OperationCancelState>& state) {
        std::lock_guard<std::mutex> lock(mu_);
        if (closed_) {
            return false;
        }
        active_states_.push_back(state);
        return true;
    }

    void remove(const std::shared_ptr<detail::OperationCancelState>& state) noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        active_states_.erase(
            std::remove(active_states_.begin(), active_states_.end(), state),
            active_states_.end());
        if (closed_ && active_states_.empty()) {
            drain_cv_.notify_all();
        }
    }

    std::mutex mu_;
    std::condition_variable drain_cv_;
    bool closed_{false};
    std::vector<std::shared_ptr<detail::OperationCancelState>> active_states_;
};

namespace detail {

struct StopCancelCallback {
    std::shared_ptr<OperationCancelState> state;

    void operator()() const noexcept {
        if (state) {
            state->request_cancel();
        }
    }
};

/// RAII operation-scoped cancellation registration linking one `OperationCancelState`
/// to both `HttpCancellationRegistry` and the caller's `std::stop_token` across all
/// retry attempts and retry delays.
class OperationCancelScope {
public:
    OperationCancelScope(HttpCancellationRegistry* registry, std::stop_token stop_token)
        : state_(std::make_shared<OperationCancelState>()),
          registration_(registry, state_),
          stop_cb_(stop_token, StopCancelCallback{state_}) {
        if (stop_token.stop_requested()) {
            state_->request_cancel();
        }
    }

    ~OperationCancelScope() = default;

    OperationCancelScope(const OperationCancelScope&) = delete;
    OperationCancelScope& operator=(const OperationCancelScope&) = delete;

    [[nodiscard]] const std::shared_ptr<OperationCancelState>& state() const noexcept {
        return state_;
    }

    [[nodiscard]] bool is_cancelled() const noexcept {
        return state_->is_cancelled();
    }

    [[nodiscard]] bool wait_for(std::chrono::milliseconds delay) noexcept {
        return state_->wait_for(delay);
    }

private:
    std::shared_ptr<OperationCancelState> state_;
    HttpCancellationRegistry::Registration registration_;
    std::stop_callback<StopCancelCallback> stop_cb_;
};

} // namespace detail

namespace detail {

[[nodiscard]] inline std::int64_t transport_current_epoch_ms() noexcept {
    const auto now = std::chrono::system_clock::now();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
}

class HttpsSyncSession {
public:
    HttpsSyncSession(boost::asio::io_context& ioc,
                     boost::asio::ssl::context& ssl_ctx,
                     const HttpsRequest& request,
                     DnsResolverService& dns_resolver)
        : ioc_(ioc),
          request_(request),
          dns_resolver_(dns_resolver),
          stream_(ioc, ssl_ctx),
          timer_(ioc),
          hook_timer_(ioc) {}

    void attach_cancel_slot(std::shared_ptr<CancelSlot> slot) noexcept {
        cancel_slot_ = std::move(slot);
    }

    void start() {
        if (handle_abort_if_needed(HttpRequestPhase::Init)) {
            return;
        }

        try {
            configure_client_tls_session(stream_, request_.tls_host);
        } catch (const std::bad_alloc&) {
            throw;
        } catch (const std::exception& e) {
            finish_with_error(HttpsError{
                HttpsErrorCode::TlsError,
                HttpRequestPhase::Init,
                std::string("TLS session configuration failed: ") + e.what(),
            });
            return;
        }

        begin_dns_resolve();
    }

    /// Invoked exclusively on the io_context thread when a phase timer expires
    /// or external cancellation is posted.
    void abort_on_io_thread(bool cancelled) noexcept {
        if (finished_) {
            return;
        }

        if (current_phase_ == HttpRequestPhase::TlsShutdown) {
            // HTTP response was already received; abort shutdown cleanly so we return promptly.
            cancel_timers_and_close_socket();
            return;
        }

        if (abort_reason_ == AbortReason::None) {
            abort_reason_ = cancelled ? AbortReason::Cancelled : AbortReason::TimedOut;
            abort_phase_ = current_phase_;
        }

        try {
            if (abort_reason_ == AbortReason::Cancelled) {
                fail_cancelled(abort_phase_);
            } else {
                fail_timed_out(abort_phase_);
            }
        } catch (...) {
            finished_ = true;
            cancel_timers_and_close_socket();
        }
    }

    /// Invoked on the requesting thread during exception unwinding before draining `ioc_`.
    /// Immediately marks the session finished and cancels all pending timers/DNS/socket ops
    /// so draining cannot block for any remaining phase timeout.
    void abort_for_teardown() noexcept {
        finished_ = true;
        cancel_timers_and_close_socket();
    }

    [[nodiscard]] HttpsResult take_result() {
        if (result_.has_value()) {
            return std::move(*result_);
        }
        return HttpsError{
            HttpsErrorCode::NetworkError,
            current_phase_,
            "HTTPS request terminated without a result",
        };
    }

private:
    enum class AbortReason {
        None,
        TimedOut,
        Cancelled,
    };

    /// Checks whether the session is already finished, cancelled, or timed out.
    /// Must be called at the start of every phase completion handler before checking `ec`
    /// or advancing to the next phase, preventing timeout-vs-completion races.
    [[nodiscard]] bool handle_abort_if_needed(HttpRequestPhase phase) {
        if (finished_) {
            return true;
        }
        if (abort_reason_ == AbortReason::Cancelled ||
            (cancel_slot_ != nullptr && cancel_slot_->is_cancel_requested())) {
            fail_cancelled(abort_reason_ == AbortReason::Cancelled ? abort_phase_ : phase);
            return true;
        }
        if (abort_reason_ == AbortReason::TimedOut) {
            fail_timed_out(abort_phase_);
            return true;
        }
        return false;
    }

    [[nodiscard]] std::chrono::milliseconds timeout_for_phase(
        HttpRequestPhase phase) const noexcept {
        switch (phase) {
            case HttpRequestPhase::DnsResolve:
                return request_.timeouts.dns_timeout;
            case HttpRequestPhase::TcpConnect:
                return request_.timeouts.connect_timeout;
            case HttpRequestPhase::TlsHandshake:
                return request_.timeouts.tls_handshake_timeout;
            case HttpRequestPhase::HttpWrite:
                return request_.timeouts.write_timeout;
            case HttpRequestPhase::HttpRead:
                return request_.timeouts.read_timeout;
            case HttpRequestPhase::TlsShutdown:
                return request_.timeouts.shutdown_timeout;
            case HttpRequestPhase::Init:
                return std::chrono::milliseconds::zero();
        }
        return std::chrono::milliseconds::zero();
    }

    void arm_phase_timer(HttpRequestPhase phase) {
        current_phase_ = phase;
        const std::uint64_t gen = ++phase_generation_;
        timer_.expires_after(timeout_for_phase(phase));
        timer_.async_wait([this, gen](const boost::system::error_code& ec) {
            if (ec || gen != phase_generation_ || finished_) {
                return;
            }
            abort_on_io_thread(/*cancelled=*/false);
        });
    }

    void disarm_phase_timer() noexcept {
        ++phase_generation_;
        timer_.cancel();
    }

    void cancel_timers_and_close_socket() noexcept {
        ++phase_generation_;
        timer_.cancel();
        hook_timer_.cancel();
        if (active_dns_job_) {
            active_dns_job_->abandon();
            active_dns_job_.reset();
        }

        auto& sock = boost::beast::get_lowest_layer(stream_);
        if (sock.is_open()) {
            boost::system::error_code ignore_ec;
            sock.cancel(ignore_ec);
            sock.shutdown(boost::asio::ip::tcp::socket::shutdown_both, ignore_ec);
            sock.close(ignore_ec);
        }
    }

    void fail_cancelled(HttpRequestPhase phase) {
        finish_with_error(HttpsError{
            HttpsErrorCode::CancelledError,
            phase,
            std::string(to_string(phase)) + " cancelled",
        });
    }

    void fail_timed_out(HttpRequestPhase phase) {
        const auto ms = timeout_for_phase(phase).count();
        finish_with_error(HttpsError{
            HttpsErrorCode::TimeoutError,
            phase,
            std::string(to_string(phase)) + " timed out after " + std::to_string(ms) + "ms",
        });
    }

    void fail_from_error_code(HttpRequestPhase phase,
                              const boost::beast::error_code& ec,
                              bool check_tls_category) {
        if (handle_abort_if_needed(phase)) {
            return;
        }

        if (ec == boost::asio::error::operation_aborted ||
            ec == boost::system::errc::operation_canceled) {
            finish_with_error(HttpsError{
                HttpsErrorCode::CancelledError,
                phase,
                std::string(to_string(phase)) + " aborted: " + ec.message(),
            });
            return;
        }

        const HttpsErrorCode code = (check_tls_category && is_tls_error_code(ec))
                                        ? HttpsErrorCode::TlsError
                                        : HttpsErrorCode::NetworkError;
        finish_with_error(HttpsError{
            code,
            phase,
            std::string(to_string(phase)) + " failed: " + ec.message(),
        });
    }

    void finish_with_error(HttpsError error) {
        if (finished_) {
            return;
        }
        finished_ = true;
        cancel_timers_and_close_socket();
        result_.emplace(std::move(error));
    }

    void finish_with_response(HttpsResponse response) {
        if (finished_) {
            return;
        }
        finished_ = true;
        cancel_timers_and_close_socket();
        result_.emplace(std::move(response));
    }

    void begin_dns_resolve() {
        if (handle_abort_if_needed(HttpRequestPhase::DnsResolve)) {
            return;
        }
        arm_phase_timer(HttpRequestPhase::DnsResolve);

        if (request_.test_hooks.simulated_dns_delay.has_value()) {
            hook_timer_.expires_after(*request_.test_hooks.simulated_dns_delay);
            hook_timer_.async_wait([this](const boost::system::error_code& ec) {
                if (handle_abort_if_needed(HttpRequestPhase::DnsResolve)) {
                    return;
                }
                if (ec) {
                    disarm_phase_timer();
                    fail_from_error_code(
                        HttpRequestPhase::DnsResolve, ec, /*check_tls_category=*/false);
                    return;
                }
                start_actual_dns_resolve();
            });
            return;
        }

        start_actual_dns_resolve();
    }

    void on_dns_resolved(const boost::system::error_code& ec,
                         std::vector<boost::asio::ip::tcp::endpoint> endpoints) {
        active_dns_job_.reset();
        if (request_.test_hooks.force_timeout_before_dns_completion && !finished_) {
            abort_on_io_thread(/*cancelled=*/false);
        }
        disarm_phase_timer();
        if (handle_abort_if_needed(HttpRequestPhase::DnsResolve)) {
            return;
        }
        if (ec) {
            fail_from_error_code(
                HttpRequestPhase::DnsResolve, ec, /*check_tls_category=*/false);
            return;
        }
        if (endpoints.empty()) {
            fail_from_error_code(
                HttpRequestPhase::DnsResolve,
                boost::asio::error::host_not_found,
                /*check_tls_category=*/false);
            return;
        }
        resolved_endpoints_ = std::move(endpoints);
        begin_tcp_connect();
    }

    void start_actual_dns_resolve() {
        if (handle_abort_if_needed(HttpRequestPhase::DnsResolve)) {
            return;
        }

        boost::asio::ip::tcp::endpoint numeric_ep;
        if (!dns_resolver_.has_custom_resolver() &&
            try_resolve_numeric_endpoint(request_.connect_host, request_.connect_port, numeric_ep)) {
            boost::asio::post(ioc_, [this, numeric_ep] {
                on_dns_resolved({}, std::vector<boost::asio::ip::tcp::endpoint>{numeric_ep});
            });
            return;
        }

        active_dns_job_ = dns_resolver_.submit(
            ioc_,
            request_.connect_host,
            request_.connect_port,
            [this](boost::system::error_code ec,
                   std::vector<boost::asio::ip::tcp::endpoint> endpoints) {
                on_dns_resolved(ec, std::move(endpoints));
            });
    }

    void begin_tcp_connect() {
        if (handle_abort_if_needed(HttpRequestPhase::TcpConnect)) {
            return;
        }
        arm_phase_timer(HttpRequestPhase::TcpConnect);

        if (request_.test_hooks.simulated_connect_delay.has_value()) {
            hook_timer_.expires_after(*request_.test_hooks.simulated_connect_delay);
            hook_timer_.async_wait([this](const boost::system::error_code& ec) {
                if (handle_abort_if_needed(HttpRequestPhase::TcpConnect)) {
                    return;
                }
                if (ec) {
                    disarm_phase_timer();
                    fail_from_error_code(
                        HttpRequestPhase::TcpConnect, ec, /*check_tls_category=*/false);
                    return;
                }
                start_actual_tcp_connect();
            });
            return;
        }

        start_actual_tcp_connect();
    }

    void start_actual_tcp_connect() {
        if (handle_abort_if_needed(HttpRequestPhase::TcpConnect)) {
            return;
        }
        boost::asio::async_connect(
            boost::beast::get_lowest_layer(stream_),
            resolved_endpoints_,
            [this](const boost::beast::error_code& ec, const boost::asio::ip::tcp::endpoint&) {
                if (request_.test_hooks.force_timeout_before_connect_completion && !finished_) {
                    abort_on_io_thread(/*cancelled=*/false);
                }
                disarm_phase_timer();
                if (handle_abort_if_needed(HttpRequestPhase::TcpConnect)) {
                    return;
                }
                if (ec) {
                    fail_from_error_code(
                        HttpRequestPhase::TcpConnect, ec, /*check_tls_category=*/false);
                    return;
                }
                begin_tls_handshake();
            });
    }

    void begin_tls_handshake() {
        if (handle_abort_if_needed(HttpRequestPhase::TlsHandshake)) {
            return;
        }
        arm_phase_timer(HttpRequestPhase::TlsHandshake);
        stream_.async_handshake(
            boost::asio::ssl::stream_base::client,
            [this](const boost::beast::error_code& ec) {
                if (request_.test_hooks.force_timeout_before_handshake_completion && !finished_) {
                    abort_on_io_thread(/*cancelled=*/false);
                }
                disarm_phase_timer();
                if (handle_abort_if_needed(HttpRequestPhase::TlsHandshake)) {
                    return;
                }
                if (ec) {
                    fail_from_error_code(
                        HttpRequestPhase::TlsHandshake, ec, /*check_tls_category=*/true);
                    return;
                }
                begin_http_write();
            });
    }

    void begin_http_write() {
        if (handle_abort_if_needed(HttpRequestPhase::HttpWrite)) {
            return;
        }
        http_req_.method(request_.method);
        http_req_.target(request_.target);
        http_req_.version(11);
        http_req_.set(boost::beast::http::field::host, request_.host_header);
        http_req_.set(boost::beast::http::field::user_agent, BOOST_BEAST_VERSION_STRING);
        for (const auto& [name, value] : request_.headers) {
            http_req_.set(name, value);
        }
        if (!request_.body.empty()) {
            http_req_.body() = request_.body;
            http_req_.prepare_payload();
        }

        arm_phase_timer(HttpRequestPhase::HttpWrite);
        boost::beast::http::async_write(
            stream_,
            http_req_,
            [this](const boost::beast::error_code& ec, std::size_t) {
                disarm_phase_timer();
                if (handle_abort_if_needed(HttpRequestPhase::HttpWrite)) {
                    return;
                }
                if (ec) {
                    fail_from_error_code(
                        HttpRequestPhase::HttpWrite, ec, /*check_tls_category=*/true);
                    return;
                }
                begin_http_read();
            });
    }

    void begin_http_read() {
        if (handle_abort_if_needed(HttpRequestPhase::HttpRead)) {
            return;
        }
        arm_phase_timer(HttpRequestPhase::HttpRead);
        boost::beast::http::async_read(
            stream_,
            read_buffer_,
            http_res_,
            [this](const boost::beast::error_code& ec, std::size_t) {
                disarm_phase_timer();
                if (handle_abort_if_needed(HttpRequestPhase::HttpRead)) {
                    return;
                }
                if (ec) {
                    fail_from_error_code(
                        HttpRequestPhase::HttpRead, ec, /*check_tls_category=*/true);
                    return;
                }

                std::vector<std::pair<std::string, std::string>> response_headers;
                response_headers.reserve(16);
                for (const auto& field : http_res_) {
                    response_headers.emplace_back(
                        std::string(field.name_string()),
                        std::string(field.value()));
                }

                received_response_ = HttpsResponse{
                    http_res_.result_int(),
                    std::move(http_res_.body()),
                    transport_current_epoch_ms(),
                    std::move(response_headers),
                };
                begin_tls_shutdown();
            });
    }

    void begin_tls_shutdown() {
        if (finished_) {
            return;
        }
        arm_phase_timer(HttpRequestPhase::TlsShutdown);
        stream_.async_shutdown([this](const boost::beast::error_code&) {
            disarm_phase_timer();
            if (finished_) {
                return;
            }
            finish_with_response(std::move(*received_response_));
        });
    }

    boost::asio::io_context& ioc_;
    const HttpsRequest& request_;
    DnsResolverService& dns_resolver_;
    boost::asio::ssl::stream<boost::asio::ip::tcp::socket> stream_;
    boost::asio::steady_timer timer_;
    boost::asio::steady_timer hook_timer_;

    std::shared_ptr<DnsResolveJob> active_dns_job_;
    std::vector<boost::asio::ip::tcp::endpoint> resolved_endpoints_;
    boost::beast::http::request<boost::beast::http::string_body> http_req_;
    boost::beast::flat_buffer read_buffer_;
    boost::beast::http::response<boost::beast::http::string_body> http_res_;

    std::shared_ptr<CancelSlot> cancel_slot_;
    HttpRequestPhase current_phase_{HttpRequestPhase::Init};
    HttpRequestPhase abort_phase_{HttpRequestPhase::Init};
    AbortReason abort_reason_{AbortReason::None};
    std::uint64_t phase_generation_{0};
    bool finished_{false};

    std::optional<HttpsResponse> received_response_;
    std::optional<HttpsResult> result_;
};

} // namespace detail

namespace detail {

[[nodiscard]] inline HttpsResult execute_single_https_attempt(
    boost::asio::ssl::context& ssl_ctx,
    const HttpsRequest& request,
    const std::shared_ptr<OperationCancelState>& cancel_state,
    DnsResolverService* dns_resolver = nullptr) {
    if (cancel_state != nullptr && cancel_state->is_cancelled()) {
        return HttpsError{
            HttpsErrorCode::CancelledError,
            HttpRequestPhase::Init,
            "Request cancelled before execution",
        };
    }

    if (!is_valid_http_timeout_config(request.timeouts)) {
        return HttpsError{
            HttpsErrorCode::NetworkError,
            HttpRequestPhase::Init,
            "Invalid HTTP timeout configuration: all timeouts must be strictly positive",
        };
    }

    DnsResolverService& active_dns_resolver =
        request.test_hooks.custom_dns_resolver
            ? *request.test_hooks.custom_dns_resolver
            : (dns_resolver != nullptr ? *dns_resolver : default_dns_resolver_service());

    try {
        boost::asio::io_context local_ioc;
        HttpsSyncSession session(local_ioc, ssl_ctx, request, active_dns_resolver);

        auto cancel_slot = std::make_shared<CancelSlot>(
            local_ioc, [&session] { session.abort_on_io_thread(/*cancelled=*/true); });
        session.attach_cancel_slot(cancel_slot);

        struct SlotDrainGuard {
            std::shared_ptr<OperationCancelState> op_state;
            std::shared_ptr<CancelSlot> slot;
            HttpsSyncSession& session;
            boost::asio::io_context& ioc;
            ~SlotDrainGuard() noexcept {
                if (op_state) {
                    op_state->detach_slot();
                }
                if (slot) {
                    slot->deactivate();
                }
                session.abort_for_teardown();
                try {
                    ioc.restart();
                    ioc.run();
                } catch (...) {
                    // Best-effort drain on unwind.
                }
            }
        };

        SlotDrainGuard drain_guard{cancel_state, cancel_slot, session, local_ioc};

        if (cancel_state != nullptr) {
            cancel_state->attach_slot(cancel_slot);
        }

        session.start();
        local_ioc.run();

        if (cancel_state != nullptr) {
            cancel_state->detach_slot();
        }
        cancel_slot->deactivate();
        local_ioc.restart();
        local_ioc.run();

        return session.take_result();
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const std::exception& e) {
        return HttpsError{
            HttpsErrorCode::NetworkError,
            HttpRequestPhase::Init,
            std::string("Unexpected HTTPS transport failure: ") + e.what(),
        };
    }
}

} // namespace detail

/// Executes a single HTTPS request synchronously on a dedicated per-request `io_context`
/// with bounded per-phase timeouts, bounded async DNS resolution, and thread-safe cancellation.
///
/// Lifetime guarantee: all asynchronous handlers (timers, socket, SSL stream, and posted
/// cancellation/DNS callbacks) finish running on `local_ioc` before this function returns
/// and before any local I/O objects are destroyed. On exception unwind, `SlotDrainGuard`
/// aborts the session before draining `local_ioc` so cleanup never blocks for remaining timeouts.
[[nodiscard]] inline HttpsResult execute_https_request(
    boost::asio::ssl::context& ssl_ctx,
    const HttpsRequest& request,
    std::stop_token stop_token = {},
    HttpCancellationRegistry* registry = nullptr,
    DnsResolverService* dns_resolver = nullptr) {
    detail::OperationCancelScope cancel_scope(registry, std::move(stop_token));
    return detail::execute_single_https_attempt(
        ssl_ctx, request, cancel_scope.state(), dns_resolver);
}

/// Outcome of an HTTPS operation executed through `execute_https_with_retry`.
struct HttpsExecutionOutcome {
    HttpsResult result;
    std::uint32_t attempts{0};
    std::optional<HttpErrorCategory> http_category{std::nullopt};
    std::optional<std::chrono::milliseconds> retry_after{std::nullopt};
    std::optional<RateLimitInfo> rate_limit{std::nullopt};
    bool retry_after_exceeded_max{false};
};

/// Executes an HTTPS operation with optional bounded retries under a single operation-scoped
/// cancellation registration spanning all attempts and cancellable retry delays.
///
/// - `make_request()` is invoked once per attempt so signed GET requests can regenerate
///   fresh timestamps and HMAC-SHA256 signatures on every retry.
/// - When `retry_eligible` is false (e.g. non-idempotent POST/DELETE order mutations),
///   at most 1 attempt is ever executed regardless of `policy.max_retries`.
/// - HTTP 429 responses whose `Retry-After` exceeds `policy.max_retry_after` fail fast
///   without sleeping or retrying, while preserving the parsed `retry_after` and `rate_limit`.
template <typename RequestFactory>
    requires std::invocable<RequestFactory&> &&
             std::same_as<std::invoke_result_t<RequestFactory&>, HttpsRequest>
[[nodiscard]] inline HttpsExecutionOutcome execute_https_with_retry(
    boost::asio::ssl::context& ssl_ctx,
    RequestFactory&& make_request,
    const HttpRetryPolicy& policy,
    bool retry_eligible,
    std::stop_token stop_token = {},
    HttpCancellationRegistry* registry = nullptr,
    DnsResolverService* dns_resolver = nullptr) {
    detail::OperationCancelScope cancel_scope(registry, std::move(stop_token));

    if (cancel_scope.is_cancelled()) {
        return HttpsExecutionOutcome{
            HttpsError{
                HttpsErrorCode::CancelledError,
                HttpRequestPhase::Init,
                "Request cancelled before execution",
            },
            0U,
            std::nullopt,
            std::nullopt,
            std::nullopt,
            false,
        };
    }

    if (!is_valid_http_retry_policy(policy)) {
        return HttpsExecutionOutcome{
            HttpsError{
                HttpsErrorCode::NetworkError,
                HttpRequestPhase::Init,
                "Invalid HTTP retry policy configuration",
            },
            0U,
            std::nullopt,
            std::nullopt,
            std::nullopt,
            false,
        };
    }

    const std::uint32_t max_attempts = retry_eligible ? (1U + policy.max_retries) : 1U;

    for (std::uint32_t attempt = 0U; attempt < max_attempts; ++attempt) {
        if (cancel_scope.is_cancelled()) {
            return HttpsExecutionOutcome{
                HttpsError{
                    HttpsErrorCode::CancelledError,
                    HttpRequestPhase::Init,
                    "Request cancelled before retry attempt",
                },
                attempt,
                std::nullopt,
                std::nullopt,
                std::nullopt,
                false,
            };
        }

        const HttpsRequest request = make_request();
        HttpsResult attempt_result = detail::execute_single_https_attempt(
            ssl_ctx, request, cancel_scope.state(), dns_resolver);
        const std::uint32_t attempts_done = attempt + 1U;
        const bool has_remaining_retries = attempts_done < max_attempts;

        if (auto* err = std::get_if<HttpsError>(&attempt_result)) {
            if (cancel_scope.is_cancelled()) {
                if (err->code == HttpsErrorCode::CancelledError) {
                    return HttpsExecutionOutcome{
                        std::move(*err),
                        attempts_done,
                        std::nullopt,
                        std::nullopt,
                        std::nullopt,
                        false,
                    };
                }
                return HttpsExecutionOutcome{
                    HttpsError{
                        HttpsErrorCode::CancelledError,
                        err->phase,
                        "Request cancelled",
                    },
                    attempts_done,
                    std::nullopt,
                    std::nullopt,
                    std::nullopt,
                    false,
                };
            }

            if (has_remaining_retries && is_retryable_transport_error(*err)) {
                const auto delay = compute_retry_delay(
                    policy, attempt, std::nullopt, sample_retry_jitter_unit());
                if (!cancel_scope.wait_for(delay)) {
                    return HttpsExecutionOutcome{
                        HttpsError{
                            HttpsErrorCode::CancelledError,
                            HttpRequestPhase::Init,
                            "Retry delay cancelled",
                        },
                        attempts_done,
                        std::nullopt,
                        std::nullopt,
                        std::nullopt,
                        false,
                    };
                }
                continue;
            }

            return HttpsExecutionOutcome{
                std::move(*err),
                attempts_done,
                std::nullopt,
                std::nullopt,
                std::nullopt,
                false,
            };
        }

        auto& response = std::get<HttpsResponse>(attempt_result);
        const auto rate_limit = parse_binance_rate_limit_headers(response.headers);
        const auto retry_after = parse_retry_after_header(response.headers);

        if (response.status == static_cast<unsigned int>(boost::beast::http::status::ok)) {
            return HttpsExecutionOutcome{
                std::move(response),
                attempts_done,
                std::nullopt,
                retry_after,
                rate_limit,
                false,
            };
        }

        if (cancel_scope.is_cancelled()) {
            return HttpsExecutionOutcome{
                HttpsError{
                    HttpsErrorCode::CancelledError,
                    HttpRequestPhase::TlsShutdown,
                    "Request cancelled",
                },
                attempts_done,
                std::nullopt,
                std::nullopt,
                std::nullopt,
                false,
            };
        }

        const HttpErrorCategory category = classify_http_status(response.status);
        if (has_remaining_retries &&
            category == HttpErrorCategory::RateLimited &&
            retry_after.has_value() &&
            *retry_after > policy.max_retry_after) {
            return HttpsExecutionOutcome{
                std::move(response),
                attempts_done,
                category,
                retry_after,
                rate_limit,
                /*retry_after_exceeded_max=*/true,
            };
        }

        if (has_remaining_retries && is_retryable_http_status(response.status)) {
            const std::optional<std::chrono::milliseconds> delay_retry_after =
                (category == HttpErrorCategory::RateLimited) ? retry_after : std::nullopt;
            const auto delay = compute_retry_delay(
                policy, attempt, delay_retry_after, sample_retry_jitter_unit());
            if (!cancel_scope.wait_for(delay)) {
                return HttpsExecutionOutcome{
                    HttpsError{
                        HttpsErrorCode::CancelledError,
                        HttpRequestPhase::Init,
                        "Retry delay cancelled",
                    },
                    attempts_done,
                    std::nullopt,
                    std::nullopt,
                    std::nullopt,
                    false,
                };
            }
            continue;
        }

        return HttpsExecutionOutcome{
            std::move(response),
            attempts_done,
            category,
            retry_after,
            rate_limit,
            false,
        };
    }

    return HttpsExecutionOutcome{
        HttpsError{
            HttpsErrorCode::NetworkError,
            HttpRequestPhase::Init,
            "HTTPS retry loop exited unexpectedly",
        },
        0U,
        std::nullopt,
        std::nullopt,
        std::nullopt,
        false,
    };
}

} // namespace QuantXCore::utils

#endif // QUANTXCORE_UTILS_HTTPS_TRANSPORT_HPP
