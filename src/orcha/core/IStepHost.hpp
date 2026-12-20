//
// IStepHost.hpp - What the engine offers a running command, beyond its
// parameters: progress reports, heartbeats, configuration and secrets.
//
// Part of the plugin ABI, built to grow without another bump: plugins only
// call it and never derive from it, so new methods are appended at the end
// (never reordered) and announced by a higher version(). A command checks
// version() before calling a method newer than version 1. Never add an
// overload of an existing name or change an existing signature (MSVC groups
// overloads in the vtable); every method stays const, and may be called from
// the command's helper threads (implementations must be thread-safe).
//

#pragma once

#include "Json.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace Orcha::Core {

    class IStepHost {
    public:
        /// Methods available: 1 = everything declared below.
        static constexpr int kVersion = 1;

        /// The version this host implements (at least 1).
        [[nodiscard]] virtual int version() const noexcept = 0;

        /**
         * @brief Report progress of a long step (shown in tracking, later in
         *        the dashboard). @p progress is a small JSON object, e.g.
         *        {"done": 3, "total": 10}. Cheap to call; may be ignored.
         */
        virtual void report_progress(const Json& progress) const = 0;

        /// Say the step is still alive (for hosts that watch for stuck steps).
        virtual void heartbeat() const = 0;

        /**
         * @brief A configuration value for this command, nullopt if not set.
         *        Scoped per plugin: a command sees only its own settings. (The
         *        server defines no plugin settings yet: nullopt today.)
         */
        [[nodiscard]] virtual std::optional<std::string> config(std::string_view key) const = 0;

        /**
         * @brief A secret for this command (API keys and the like), nullopt if
         *        not set; scoped like config(). Never echo it into output or
         *        logs: output is stored in run history. (None defined yet.)
         */
        [[nodiscard]] virtual std::optional<std::string> secret(std::string_view name) const = 0;

    protected:
        IStepHost() = default;
        IStepHost(const IStepHost&) = default;
        IStepHost& operator=(const IStepHost&) = default;
        ~IStepHost() = default;   // not owned by plugins: never deleted through this
    };

} // namespace Orcha::Core
