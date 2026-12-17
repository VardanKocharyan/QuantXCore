#ifndef QUANTXCORE_UTILS_HTTPS_TRANSPORT_HPP
#define QUANTXCORE_UTILS_HTTPS_TRANSPORT_HPP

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
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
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
};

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

/// Cancellable handle for a single DNS lookup submitted to `DnsResolverService`.
///
/// Calling `abandon()` immediately detaches the caller's `io_context` and releases
/// its work guard so the caller's `io_context::run()` can exit promptly on timeout
/// or cancellation without waiting for an in-flight OS `getaddrinfo()` call.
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

    /// Thread-safe: detaches caller_ioc and releases its work guard immediately.
    void abandon() noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        abandoned_ = true;
        caller_ioc_ = nullptr;
        on_complete_ = nullptr;
        work_guard_.reset();
    }

    /// Invoked by a resolver worker thread upon completion.
    /// Holds `mu_` across `boost::asio::post` so `caller_ioc_` cannot be destroyed
    /// concurrently by `abandon()` while posting.
    void complete(boost::system::error_code ec,
                  std::vector<boost::asio::ip::tcp::endpoint> endpoints) noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        if (abandoned_ || caller_ioc_ == nullptr || !on_complete_) {
            return;
        }
        auto* const ioc = caller_ioc_;
        auto cb = std::move(on_complete_);
        auto wg = std::move(work_guard_);
        caller_ioc_ = nullptr;
        on_complete_ = nullptr;
        work_guard_.reset();

        try {
            boost::asio::post(
                *ioc,
                [cb = std::move(cb),
                 wg = std::move(wg),
                 ec,
                 eps = std::move(endpoints)]() mutable {
                    wg.reset();
                    cb(ec, std::move(eps));
                });
        } catch (...) {
            // If posting fails, releasing wg allows caller_ioc to exit cleanly.
        }
    }

private:
    std::string host_;
    std::string port_;

    mutable std::mutex mu_;
    bool abandoned_{false};
    boost::asio::io_context* caller_ioc_{nullptr};
    CompletionFn on_complete_;
    std::optional<boost::asio::executor_work_guard<boost::asio::io_context::executor_type>>
        work_guard_;
};

/// Bounded fixed-size worker pool for asynchronous DNS resolution.
///
/// Guarantees:
/// - Per-request DNS timeouts and cancellations return promptly via `DnsResolveJob::abandon()`
///   without blocking on per-request `io_context` teardown.
/// - Fixed worker count (`worker_count`) and bounded pending queue (`max_queue_size`);
///   no detached threads and no unbounded thread growth.
/// - Workers are lazily started on first non-numeric lookup and cleanly joined on destruction.
///
/// OS limitation:
/// - Underlying POSIX `getaddrinfo()` is not interruptible mid-syscall without an external
///   async DNS library (e.g. c-ares). An abandoned in-flight OS lookup continues occupying its
///   worker slot until `getaddrinfo()` returns, and `~DnsResolverService()` joins its workers.
class DnsResolverService {
public:
    static constexpr std::size_t kDefaultWorkerCount = 4;
    static constexpr std::size_t kDefaultMaxQueueSize = 64;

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
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (stopping_ || queue_.size() >= max_queue_size_) {
                const auto ec = stopping_ ? boost::asio::error::operation_aborted
                                          : boost::asio::error::try_again;
                boost::asio::post(
                    caller_ioc, [cb = std::move(on_complete), ec]() mutable { cb(ec, {}); });
                return nullptr;
            }
            ensure_workers_started_locked();
            job = std::make_shared<DnsResolveJob>(
                caller_ioc, std::move(host), std::move(port), std::move(on_complete));
            queue_.push_back(job);
        }
        cv_.notify_one();
        return job;
    }

    void shutdown() noexcept {
        std::vector<std::thread> to_join;
        std::deque<std::shared_ptr<DnsResolveJob>> aborted_jobs;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (stopping_) {
                return;
            }
            stopping_ = true;
            aborted_jobs.swap(queue_);
            to_join.swap(workers_);
        }
        cv_.notify_all();
        for (const auto& job : aborted_jobs) {
            if (job) {
                job->complete(boost::asio::error::operation_aborted, {});
            }
        }
        for (auto& w : to_join) {
            if (w.joinable()) {
                w.join();
            }
        }
    }

private:
    void ensure_workers_started_locked() {
        if (workers_started_) {
            return;
        }
        workers_started_ = true;
        workers_.reserve(worker_count_);
        for (std::size_t i = 0; i < worker_count_; ++i) {
            workers_.emplace_back([this] { worker_loop(); });
        }
    }

    void worker_loop() {
        while (true) {
            std::shared_ptr<DnsResolveJob> job;
            {
                std::unique_lock<std::mutex> lock(mu_);
                cv_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
                if (stopping_ && queue_.empty()) {
                    return;
                }
                job = std::move(queue_.front());
                queue_.pop_front();
            }

            if (!job || job->is_abandoned()) {
                continue;
            }

            std::vector<boost::asio::ip::tcp::endpoint> endpoints;
            boost::system::error_code ec;
            try {
                ec = resolve_fn_(job->host(), job->port(), endpoints);
            } catch (...) {
                ec = boost::asio::error::fault;
            }
            job->complete(ec, std::move(endpoints));
        }
    }

    std::size_t worker_count_;
    std::size_t max_queue_size_;
    bool has_custom_resolver_{false};
    DnsResolveFn resolve_fn_;

    std::mutex mu_;
    std::condition_variable cv_;
    bool stopping_{false};
    bool workers_started_{false};
    std::deque<std::shared_ptr<DnsResolveJob>> queue_;
    std::vector<std::thread> workers_;
};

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

} // namespace detail

/// Thread-safe registry of currently in-flight HTTPS requests for a client instance.
///
/// Calling `cancel_all()` cancels all currently active requests without affecting
/// subsequent requests started after `cancel_all()` returns.
class HttpCancellationRegistry {
public:
    class Registration {
    public:
        Registration(HttpCancellationRegistry* registry, std::shared_ptr<detail::CancelSlot> slot)
            : registry_(registry), slot_(std::move(slot)) {
            if (registry_ != nullptr && slot_ != nullptr) {
                registry_->add(slot_);
            }
        }

        ~Registration() {
            if (registry_ != nullptr && slot_ != nullptr) {
                registry_->remove(slot_);
            }
        }

        Registration(const Registration&) = delete;
        Registration& operator=(const Registration&) = delete;

    private:
        HttpCancellationRegistry* registry_{nullptr};
        std::shared_ptr<detail::CancelSlot> slot_;
    };

    void cancel_all() noexcept {
        std::vector<std::shared_ptr<detail::CancelSlot>> snapshot;
        {
            std::lock_guard<std::mutex> lock(mu_);
            snapshot = active_slots_;
        }
        for (const auto& slot : snapshot) {
            if (slot) {
                slot->request_cancel();
            }
        }
    }

private:
    void add(const std::shared_ptr<detail::CancelSlot>& slot) {
        std::lock_guard<std::mutex> lock(mu_);
        active_slots_.push_back(slot);
    }

    void remove(const std::shared_ptr<detail::CancelSlot>& slot) noexcept {
        std::lock_guard<std::mutex> lock(mu_);
        active_slots_.erase(
            std::remove(active_slots_.begin(), active_slots_.end(), slot),
            active_slots_.end());
    }

    std::mutex mu_;
    std::vector<std::shared_ptr<detail::CancelSlot>> active_slots_;
};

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

                received_response_ = HttpsResponse{
                    http_res_.result_int(),
                    std::move(http_res_.body()),
                    transport_current_epoch_ms(),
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
    if (stop_token.stop_requested()) {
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
        detail::HttpsSyncSession session(local_ioc, ssl_ctx, request, active_dns_resolver);

        auto cancel_slot = std::make_shared<detail::CancelSlot>(
            local_ioc, [&session] { session.abort_on_io_thread(/*cancelled=*/true); });
        session.attach_cancel_slot(cancel_slot);

        struct SlotDrainGuard {
            std::shared_ptr<detail::CancelSlot> slot;
            detail::HttpsSyncSession& session;
            boost::asio::io_context& ioc;
            ~SlotDrainGuard() noexcept {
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

        SlotDrainGuard drain_guard{cancel_slot, session, local_ioc};

        {
            HttpCancellationRegistry::Registration registration(registry, cancel_slot);
            std::stop_callback stop_cb(
                stop_token, [cancel_slot] { cancel_slot->request_cancel(); });

            // Re-check after registering the stop callback in case stop was requested concurrently.
            if (stop_token.stop_requested()) {
                cancel_slot->request_cancel();
            }

            session.start();
            local_ioc.run();
        }

        // stop_cb and registration are destroyed; explicitly deactivate and drain before taking result.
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

} // namespace QuantXCore::utils

#endif // QUANTXCORE_UTILS_HTTPS_TRANSPORT_HPP
