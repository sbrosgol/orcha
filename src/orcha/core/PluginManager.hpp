//
// PluginManager.hpp - Plugin lifecycle management
// Created as part of architectural improvements
//

#pragma once

#include "IPluginDiscovery.hpp"
#include "ICommandRegistry.hpp"
#include "DependencyResolver.hpp"
#include "PluginDenylist.hpp"
#include "PluginSources.hpp"
#include "../utils/ILogger.hpp"
#include <memory>
#include <functional>
#include <thread>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <stop_token>
#include <map>
#include <unordered_map>

namespace Orcha::Core {

    /**
     * @class PluginDiscoveryService
     * @brief Default implementation of IPluginDiscovery.
     *
     * Discovers plugins by looking for manifest.json files or
     * directly scanning for library files.
     */
    class PluginDiscoveryService : public IPluginDiscovery {
    public:
        [[nodiscard]] std::vector<PluginMetadata> scan_plugins(
            const std::filesystem::path& directory) const override;

        [[nodiscard]] std::optional<PluginMetadata> get_plugin_info(
            const std::filesystem::path& library_path) const override;

    private:
        [[nodiscard]] std::optional<PluginMetadata> load_manifest(
            const std::filesystem::path& manifest_path) const;

        [[nodiscard]] PluginMetadata create_basic_metadata(
            const std::filesystem::path& library_path) const;
    };

    /**
     * @class PluginManager
     * @brief Manages plugin lifecycle including discovery, loading, and hot-reload.
     */
    class PluginManager {
    public:
        using PluginCallback = std::function<void(const std::string& plugin_name)>;

        /**
         * @brief Construct PluginManager with dependencies.
         */
        PluginManager(std::shared_ptr<IMutableCommandRegistry> registry,
                      std::shared_ptr<IPluginDiscovery> discovery,
                      std::shared_ptr<Utils::ILogger> logger);

        ~PluginManager();

        // Prevent copying
        PluginManager(const PluginManager&) = delete;
        PluginManager& operator=(const PluginManager&) = delete;

        /**
         * @struct LoadResult
         * @brief Result of loading plugins from a directory.
         */
        struct LoadResult {
            size_t loaded_count = 0;
            size_t failed_count = 0;
            std::vector<std::string> load_order;
            std::optional<DependencyError> dependency_error;
            /// Uploaded plugins built for another plugin ABI or toolchain whose
            /// bundled version was loaded instead (rebuild the upload).
            std::vector<std::string> fell_back_to_bundled;

            [[nodiscard]] bool has_dependency_error() const {
                return dependency_error.has_value();
            }
        };

        /**
         * @brief Scan and load all plugins from directory with dependency ordering.
         * @param directory Plugin directory path.
         * @param strict_dependencies If true, fail on missing dependencies.
         * @return LoadResult with statistics and any errors.
         */
        LoadResult load_plugins_from_directory(
            const std::filesystem::path& directory,
            bool strict_dependencies = false);

        /**
         * @brief Load the bundled and uploaded plugins (an uploaded plugin
         *        overrides a bundled one with the same name), with dependency
         *        ordering across both directories.
         */
        LoadResult load_plugins(const PluginSources& sources, bool strict_dependencies = false);

        /**
         * @brief Scan and load all plugins (legacy overload for backward compatibility).
         * @param directory Plugin directory path.
         * @return Number of plugins loaded.
         */
        [[deprecated("Use load_plugins_from_directory with LoadResult instead")]]
        size_t load_plugins_from_directory_legacy(const std::filesystem::path& directory);

        /**
         * @brief Load a specific plugin by path.
         * @param library_path Path to plugin library.
         * @return True if loading succeeded.
         */
        bool load_plugin(const std::filesystem::path& library_path);

        /**
         * @brief load_plugin() that says why loading failed (no metadata,
         *        already loaded, or the registry's reason: dlopen error, ABI
         *        mismatch, ...).
         */
        [[nodiscard]] Result<void, std::string> try_load_plugin(const std::filesystem::path& library_path);

        /// An upload that did not fit this server (plugin ABI / build
        /// fingerprint), whose bundled plugin was loaded instead.
        struct IncompatibleUpload {
            std::string version;   ///< the upload's
            std::string reason;    ///< the registry's refusal
        };

        /**
         * @brief Load the plugin named @p name as @p sources resolve it: the
         *        upload if there is one, else the bundled plugin; an upload
         *        refused for its ABI gives way to the bundled plugin it
         *        overrides (recorded, see incompatible_upload()). Used at
         *        startup, by admin "enable" and by install rollback, so they
         *        all agree. Does not consult the denylist.
         */
        [[nodiscard]] Result<void, std::string> load_effective(const std::string& name,
                                                               const PluginSources& sources);

        /// Set while @p name runs its bundled build because its upload did not fit.
        [[nodiscard]] std::optional<IncompatibleUpload> incompatible_upload(const std::string& name) const;

        /**
         * @brief Unload a plugin by name.
         * @param name Plugin name.
         * @return True if unloading succeeded.
         */
        bool unload_plugin(const std::string& name);

        /**
         * @brief Reload a plugin (unload + load).
         * @param name Plugin name.
         * @return True if reload succeeded.
         */
        bool reload_plugin(const std::string& name);

        /**
         * @brief Get metadata for a loaded plugin.
         */
        [[nodiscard]] std::optional<PluginMetadata> get_plugin_metadata(
            const std::string& name) const;

        /**
         * @brief Get all loaded plugin metadata.
         */
        [[nodiscard]] std::vector<PluginMetadata> get_all_plugins() const;

        /**
         * @brief Start watching a directory for plugin changes.
         * @param directory Directory to watch.
         * @param interval_ms Scan interval in milliseconds.
         */
        void start_watching(const std::filesystem::path& directory,
                           std::chrono::milliseconds interval_ms);

        /**
         * @brief Stop watching for plugin changes. Returns promptly: the
         *        watcher's wait between scans is interrupted.
         */
        void stop_watching();

        /**
         * @brief Check if watching is active.
         */
        [[nodiscard]] bool is_watching() const { return watching_.load(); }

        /**
         * @brief Set the persistent denylist. Denylisted plugin names are skipped
         *        when scanning a directory in load_plugins_from_directory.
         */
        void set_denylist(std::shared_ptr<IPluginDenylist> denylist) {
            denylist_ = std::move(denylist);
        }

        // Event callbacks
        void on_plugin_loaded(PluginCallback callback);
        void on_plugin_unloaded(PluginCallback callback);
        void on_plugin_error(std::function<void(const std::string&, const std::string&)> callback);

    private:
        /// @p bundled_fallbacks: by name, the bundled plugin an upload in
        /// @p plugins overrides, loaded instead if the upload's ABI does not fit.
        /// Loads @p upload, or @p fallback if the upload's ABI does not fit.
        Result<void, std::string> load_with_fallback(const PluginMetadata& upload,
                                                     const PluginMetadata* fallback);
        LoadResult load_plugin_list(std::vector<PluginMetadata> plugins, const std::string& where,
                                    bool strict_dependencies,
                                    const std::map<std::string, PluginMetadata>& bundled_fallbacks = {});
        void watch_thread_func(std::stop_token stop);
        void notify_loaded(const std::string& name);
        void notify_unloaded(const std::string& name);
        void notify_error(const std::string& name, const std::string& error);

        std::shared_ptr<IMutableCommandRegistry> registry_;
        std::shared_ptr<IPluginDiscovery> discovery_;
        std::shared_ptr<Utils::ILogger> logger_;
        std::shared_ptr<IPluginDenylist> denylist_;

        mutable std::mutex mutex_;
        std::unordered_map<std::string, PluginMetadata> loaded_plugins_;
        std::map<std::string, IncompatibleUpload> incompatible_uploads_;   ///< guarded by mutex_
        std::unordered_map<std::string, std::filesystem::file_time_type> plugin_timestamps_;
        // Command names each plugin registered (a plugin's command name often
        // differs from its library/plugin name), used to unregister on unload.
        std::unordered_map<std::string, std::vector<std::string>> plugin_commands_;

        // Watching. watch_control_mutex_ serialises start/stop (they can be
        // called concurrently from admin API requests); the directory and
        // interval are only written while the watcher thread is not running.
        std::mutex watch_control_mutex_;
        std::atomic<bool> watching_{false};
        std::mutex watch_wait_mutex_;
        std::condition_variable_any watch_cv_;
        std::filesystem::path watch_directory_;
        std::chrono::milliseconds watch_interval_{5000};
        std::jthread watch_thread_;   // last: stopped/joined before the members it uses

        // Callbacks
        std::vector<PluginCallback> on_loaded_callbacks_;
        std::vector<PluginCallback> on_unloaded_callbacks_;
        std::vector<std::function<void(const std::string&, const std::string&)>> on_error_callbacks_;
    };

} // namespace Orcha::Core
