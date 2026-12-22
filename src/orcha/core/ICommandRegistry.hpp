//
// ICommandRegistry.hpp - Interface for command registry
// Created as part of architectural improvements
//

#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <memory>
#include "Result.hpp"

namespace Orcha::Core {

    // Forward declaration
    class ICommand;

    /// Prefixes of try_load_command_library() refusals for a plugin built
    /// for another plugin ABI version or toolchain (fingerprint).
    inline constexpr std::string_view kAbiVersionRefusal = "was built for plugin ABI ";
    inline constexpr std::string_view kAbiFingerprintRefusal = "was built with ";

    /// Whether a load error says the plugin was built for another ABI.
    [[nodiscard]] inline bool is_plugin_abi_mismatch(std::string_view load_error) {
        return load_error.find(kAbiVersionRefusal) != std::string_view::npos ||
               load_error.find(kAbiFingerprintRefusal) != std::string_view::npos;
    }

    /**
     * @interface ICommandRegistry
     * @brief Abstract interface for command registration and retrieval.
     *
     * This interface allows for dependency injection and testability
     * by abstracting the command registry implementation.
     */
    class ICommandRegistry {
    public:
        virtual ~ICommandRegistry() = default;

        /**
         * @brief Retrieve a command by name.
         * @param name The unique name of the command.
         * @return Shared pointer to the command, or nullptr if not found.
         */
        [[nodiscard]] virtual std::shared_ptr<ICommand> get_command(const std::string& name) const = 0;

        /**
         * @brief List all registered command names.
         * @return Vector of command names.
         */
        [[nodiscard]] virtual std::vector<std::string> list_commands() const = 0;

        /**
         * @brief Check if a command exists.
         * @param name The command name to check.
         * @return True if command exists.
         */
        [[nodiscard]] virtual bool has_command(const std::string& name) const = 0;

        /**
         * @brief Get the number of registered commands.
         * @return Count of registered commands.
         */
        [[nodiscard]] virtual size_t command_count() const = 0;
    };

    /**
     * @interface IMutableCommandRegistry
     * @brief Extended interface that allows command registration.
     *
     * Separates read and write operations for better abstraction.
     */
    class IMutableCommandRegistry : public ICommandRegistry {
    public:
        /**
         * @brief Load a command from a shared library.
         * @param path             Path to the shared library.
         * @param expected_command The name the command must have (the plugin's
         *        name, from its manifest or file name, which a signed upload
         *        binds); checked before it is registered. nullopt: no check,
         *        for tests that load a library directly (never in production).
         * @return Ok, or why it was refused (dlopen error, plugin ABI
         *         mismatch, missing factory, wrong command name, name already
         *         registered, ...).
         */
        [[nodiscard]] virtual Result<void, std::string> try_load_command_library(
            const std::string& path, const std::optional<std::string>& expected_command) = 0;

        /// try_load_command_library() for callers that only need success.
        [[nodiscard]] bool load_command_library(const std::string& path,
                                                const std::optional<std::string>& expected_command) {
            return try_load_command_library(path, expected_command).is_ok();
        }

        /**
         * @brief Register a command instance directly.
         * @param command The command to register (shared ownership).
         * @return True if registration succeeded.
         */
        [[nodiscard]] virtual bool register_command(std::shared_ptr<ICommand> command) = 0;

        /**
         * @brief Unregister a command by name.
         * @param name The command name to unregister.
         * @return True if unregistration succeeded.
         */
        [[nodiscard]] virtual bool unregister_command(const std::string& name) = 0;
    };

} // namespace Orcha::Core
