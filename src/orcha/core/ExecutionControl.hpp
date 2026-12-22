//
// ExecutionControl.hpp - Cancellation and deadline handed to a running command.
//
// Commands run synchronously on the caller's thread and cannot be preempted
// safely, so timeouts and cancellation are cooperative: a command that blocks
// (a child process, a network call) should poll should_stop() or use
// remaining() to bound its waits, and return promptly once it is true. The
// engine still fails a step that returns after its deadline.
//
// Part of the plugin ABI (passed by reference): changing its layout needs a
// kPluginAbiVersion bump. Copies share what the command observed (whether it
// saw the stop), so handing a copy to a helper thread is fine. A helper must
// finish before the command returns. The layout is frozen for ABI 3: new
// per-call data goes through IStepHost (host()), never in here.
//

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>

namespace Orcha::Core {

    class IStepHost;

    class ExecutionControl {
    public:
        using Clock = std::chrono::steady_clock;

        /// Never stops and has no deadline.
        ExecutionControl() : observed_(std::make_shared<Observed>()) {}

        /**
         * @param attempt          1 for the first attempt of a step, 2.. for retries.
         * @param idempotency_key  Same for every attempt of one step of one run
         *                         (its rollback gets a different one); opaque,
         *                         at most 64 characters: a command that changes
         *                         something elsewhere can pass it on (e.g. an
         *                         Idempotency-Key header) so that a retried
         *                         call takes effect once.
         * @param max_output_bytes The step's output limit (0 = none known).
         * @param host             The engine's services for this call, or null.
         */
        ExecutionControl(std::stop_token stop, std::optional<Clock::time_point> deadline,
                         int attempt = 1, std::string idempotency_key = {},
                         std::size_t max_output_bytes = 0, const IStepHost* host = nullptr)
            : stop_(std::move(stop)), deadline_(deadline), attempt_(attempt),
              idempotency_key_(std::move(idempotency_key)), max_output_bytes_(max_output_bytes),
              host_(host), observed_(std::make_shared<Observed>()) {}

        /**
         * @brief Services the engine offers this call (progress, config,
         *        secrets; see IStepHost), or nullptr (tests, direct calls).
         *        Valid until the command returns.
         */
        [[nodiscard]] const IStepHost* host() const noexcept { return host_; }

        /**
         * @brief Requested when the run is cancelled (e.g. server shutdown).
         *        Taking it counts as seeing the stop (the helper it is handed
         *        to may act on it); see unobserved_stop_token().
         */
        [[nodiscard]] const std::stop_token& stop_token() const noexcept {
            note_stop_observed();
            return stop_;
        }

        /**
         * @brief The stop token, for a helper whose failure the command itself
         *        attributes: it calls stop_requested() (or note_stop_observed())
         *        when the helper failed because of the stop, and otherwise
         *        reports the failure as its own.
         */
        [[nodiscard]] const std::stop_token& unobserved_stop_token() const noexcept { return stop_; }

        /// Mark that the command acted on the stop (e.g. a nested run it
        /// started ended as cancelled).
        void note_stop_observed() const noexcept {
            if (observed_) observed_->stop_seen.store(true, std::memory_order_relaxed);
        }

        /// Point in time by which the command must finish, if any.
        [[nodiscard]] std::optional<Clock::time_point> deadline() const noexcept { return deadline_; }

        [[nodiscard]] bool stop_requested() const noexcept {
            const bool stopped = stop_.stop_requested();
            if (stopped) note_stop_observed();
            return stopped;
        }

        /// 1-based attempt number (above 1 when the step is being retried).
        [[nodiscard]] int attempt() const noexcept { return attempt_; }

        /**
         * @brief The step's output limit in bytes (workflow.max_step_output_bytes),
         *        0 if none is known. A larger output fails the step, so a command
         *        need not keep more than this; Process and HttpClient use it.
         */
        [[nodiscard]] std::size_t max_output_bytes() const noexcept { return max_output_bytes_; }

        /// @p backstop, lowered to max_output_bytes() when that is smaller.
        [[nodiscard]] std::size_t output_cap(std::size_t backstop) const noexcept {
            return max_output_bytes_ > 0 ? std::min(backstop, max_output_bytes_) : backstop;
        }

        /// Stable per step of a run across its attempts; empty outside a run.
        /// Opaque (never parse it); the rollback gets a different key.
        [[nodiscard]] const std::string& idempotency_key() const noexcept { return idempotency_key_; }

        /**
         * @brief Whether the command may have acted on the stop: it (or a
         *        copy of this control) saw stop_requested()/should_stop()
         *        return true, took stop_token(), or called note_stop_observed().
         *        The engine reports a failure as caused by a cancel only then;
         *        otherwise it was the command's own.
         */
        [[nodiscard]] bool stop_may_have_been_seen() const noexcept {
            return observed_ && observed_->stop_seen.load(std::memory_order_relaxed);
        }

        [[nodiscard]] bool expired() const {
            return deadline_ && Clock::now() >= *deadline_;
        }

        /// True once the command should give up: cancelled or past its deadline.
        [[nodiscard]] bool should_stop() const { return stop_requested() || expired(); }

        /// Time left before the deadline (never negative); nullopt if unbounded.
        [[nodiscard]] std::optional<std::chrono::milliseconds> remaining() const {
            if (!deadline_) {
                return std::nullopt;
            }
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                *deadline_ - Clock::now());
            return std::max(left, std::chrono::milliseconds::zero());
        }

    private:
        std::stop_token stop_;
        std::optional<Clock::time_point> deadline_;
        int attempt_ = 1;
        std::string idempotency_key_;
        std::size_t max_output_bytes_ = 0;
        const IStepHost* host_ = nullptr;
        /// Shared by copies; set from the command's threads, read by the
        /// engine after the command returned (which orders the writes).
        struct Observed {
            std::atomic<bool> stop_seen{false};
        };
        std::shared_ptr<Observed> observed_;
    };

} // namespace Orcha::Core
