#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <vector>
#include <yaml-cpp/yaml.h>

#include "dashboard_config.hpp"
#include "extended_yaml_parser.hpp"
#include "vfs_adapter.hpp"

namespace flapi {

class DatabaseManager;

class DashboardLoader {
public:
    using SqlScalarQueryFn = std::function<std::string(const std::string& sql, const std::string& script_arg)>;

    /// True if `node` is a YAML map with a top-level `dashboard` block.
    static bool isDashboardYaml(const YAML::Node& node);

    /// Parse a dashboard YAML file and load its referenced SQL script.
    static DashboardConfig parseFromFile(const std::string& yaml_file_path,
                                         const std::filesystem::path& project_base_dir,
                                         ExtendedYamlParser& yaml_parser,
                                         IFileProvider& file_provider);

    /// Parse a dashboard YAML node with explicit directory context.
    static DashboardConfig parseFromYaml(const YAML::Node& root,
                                         const std::filesystem::path& yaml_dir,
                                         const std::filesystem::path& project_base_dir,
                                         const std::string& config_file_path,
                                         IFileProvider& file_provider);

    /// Validate and plan a dashboard using the supplied scalar SQL query callback
    /// (`anofox_lint_dashboard(?)` and `anofox_plan_dashboard(?)`).
    static void planAndLint(DashboardConfig& dashboard, const SqlScalarQueryFn& query_fn);

    /// Validate and plan a dashboard against a live DuckDB DatabaseManager.
    static void planAndLint(DashboardConfig& dashboard, DatabaseManager& db_manager);

    /// Plan and lint every dashboard in `dashboards`. When `collect_errors` is false,
    /// throws on the first lint or plan error; when true, returns all errors.
    static std::vector<std::string> planAndLintAll(std::vector<DashboardConfig>& dashboards,
                                                   DatabaseManager& db_manager,
                                                   bool collect_errors = false);
};

}  // namespace flapi
