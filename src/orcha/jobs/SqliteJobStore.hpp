//
// SqliteJobStore.hpp - SQLite-backed IJobStore (Phase 2)
//

#pragma once

#include "IJobStore.hpp"
#include "FieldCipher.hpp"
#include "../utils/ILogger.hpp"
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <string>

struct sqlite3; // forward declaration; sqlite3.h is included only in the .cpp

namespace Orcha::Jobs {

    /**
     * @class SqliteJobStore
     * @brief Stores job definitions and run history in a SQLite database.
     *
     * All access is serialized through a mutex; the store owns a single
     * connection. The schema is created on construction if absent.
     */
    class SqliteJobStore : public IJobStore {
    public:
        /**
         * @brief Open (or create) the database at @p db_path and ensure schema.
         * @throws std::runtime_error if the database cannot be opened/initialised.
         */
        explicit SqliteJobStore(const std::string& db_path,
                                std::shared_ptr<Utils::ILogger> logger = nullptr);

        /// Keep at most @p max finished runs (0 = unlimited); pruned
        /// periodically on insert.
        void set_max_runs(size_t max);
        /// Secret behind the key that encrypts runs' inputs and outputs
        /// (the server's `<db_path>.key`). Until set, a random one for this
        /// process: values stored meanwhile cannot be read after a restart.
        /// The first secret set is remembered (a key check, not the key): a
        /// different one later is logged as an error, since values stored
        /// under the old one then read as null.
        /// @return false if the database was sealed under another secret.
        bool set_field_secret(std::string_view secret);
        /// Store no inputs/outputs from now on (NULL): for a process that
        /// has no access to the server's secret (the CLI before it exists).
        void disable_field_storage();
        ~SqliteJobStore() override;

        SqliteJobStore(const SqliteJobStore&) = delete;
        SqliteJobStore& operator=(const SqliteJobStore&) = delete;

        // IJobStore - jobs
        [[nodiscard]] std::vector<JobDefinition> list_jobs() const override;
        [[nodiscard]] std::optional<JobDefinition> get_job(const std::string& id) const override;
        [[nodiscard]] std::optional<JobDefinition> get_job_by_name(
            const std::string& name) const override;
        [[nodiscard]] bool create_job(JobDefinition& job) override;
        [[nodiscard]] bool update_job(const JobDefinition& job) override;
        [[nodiscard]] bool delete_job(const std::string& id) override;

        // IJobStore - runs
        [[nodiscard]] bool insert_run(RunRecord& run) override;
        [[nodiscard]] bool update_run(const RunRecord& run) override;
        size_t mark_interrupted_runs(const std::string& reason) override;
        size_t prune_runs(size_t keep) override;
        [[nodiscard]] bool persistent() const override { return persistent_; }
        [[nodiscard]] std::vector<RunRecord> list_runs(
            const std::optional<std::string>& job_id, size_t limit) const override;
        [[nodiscard]] std::optional<RunRecord> get_run(const std::string& id) const override;

    private:
        void init_schema();
        void migrate_schema();
        template <class HasColumn, class RunDdl>
        void migrate_to_v1(const HasColumn& has_column, const RunDdl& run_ddl);
        /// NULL for null, else the sealed JSON text.
        [[nodiscard]] std::optional<std::string> seal_field(const Json& value, const std::string& run_id,
                                                            std::string_view field) const;
        [[nodiscard]] Json open_field(const std::string& text, const std::string& run_id,
                                      std::string_view field) const;
        void open_fields(RunRecord& run, const std::string& inputs, const std::string& outputs) const;

        size_t prune_runs_locked(size_t keep);

        sqlite3* db_ = nullptr;
        std::shared_ptr<Utils::ILogger> logger_;
        mutable std::mutex mutex_;
        /// Identifies this process's runs (runs.owner), so startup recovery
        /// never touches runs another live process is executing.
        std::string owner_;
        bool persistent_ = true;
        size_t max_runs_ = 0;
        size_t inserts_since_prune_ = 0;
        std::optional<FieldCipher> cipher_;    ///< guarded by mutex_; nullopt = store none
        mutable bool warned_unreadable_ = false;   ///< guarded by mutex_
    };

} // namespace Orcha::Jobs
