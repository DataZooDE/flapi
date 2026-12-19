#include "external_access_policy.hpp"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <mutex>
#include <unordered_set>
#include <cctype>
#include <stdexcept>

#include "duckdb.hpp"
#include "duckdb/function/scalar_macro_function.hpp"
#include "duckdb/function/table_macro_function.hpp"
#include "duckdb/parser/constraints/check_constraint.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/parsed_data/alter_info.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/parsed_data/create_index_info.hpp"
#include "duckdb/parser/parsed_data/create_info.hpp"
#include "duckdb/parser/parsed_data/create_macro_info.hpp"
#include "duckdb/parser/parsed_data/create_schema_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/create_type_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/parsed_data/drop_info.hpp"
#include "duckdb/parser/parsed_data/load_info.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/query_node/delete_query_node.hpp"
#include "duckdb/parser/query_node/merge_query_node.hpp"
#include "duckdb/parser/query_node/update_query_node.hpp"
#include "duckdb/parser/result_modifier.hpp"
#include "duckdb/parser/statement/alter_statement.hpp"
#include "duckdb/parser/statement/call_statement.hpp"
#include "duckdb/parser/statement/copy_statement.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/delete_statement.hpp"
#include "duckdb/parser/statement/drop_statement.hpp"
#include "duckdb/parser/statement/execute_statement.hpp"
#include "duckdb/parser/statement/explain_statement.hpp"
#include "duckdb/parser/statement/insert_statement.hpp"
#include "duckdb/parser/statement/load_statement.hpp"
#include "duckdb/parser/statement/merge_into_statement.hpp"
#include "duckdb/parser/statement/multi_statement.hpp"
#include "duckdb/parser/statement/pragma_statement.hpp"
#include "duckdb/parser/statement/prepare_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/statement/set_statement.hpp"
#include "duckdb/parser/statement/update_statement.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/setting_info.hpp"

namespace flapi {

namespace {

std::atomic<bool> g_external_access_restricted{false};

// -1 = no CLI override (consult FLAPI_EXTERNAL_ACCESS_FLOOR),
//  0 = None, 1 = Full, 2 = Restricted.
std::atomic<int> g_floor_override{-1};

std::string Lowered(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

std::string LoadVerb(duckdb::LoadType type) {
    switch (type) {
        case duckdb::LoadType::INSTALL:
            return "INSTALL";
        case duckdb::LoadType::FORCE_INSTALL:
            return "FORCE INSTALL";
        case duckdb::LoadType::CREATE_REPOSITORY:
            return "CREATE REPOSITORY";
        case duckdb::LoadType::DROP_REPOSITORY:
            return "DROP REPOSITORY";
        default:
            return "LOAD";
    }
}

// Catalog objects a template may create, drop or alter. A SECRET is not one of
// them: secrets are instance-wide and redirect every read of their scope.
bool AllowedCatalogType(duckdb::CatalogType type) {
    switch (type) {
        case duckdb::CatalogType::TABLE_ENTRY:
        case duckdb::CatalogType::VIEW_ENTRY:
        case duckdb::CatalogType::MACRO_ENTRY:
        case duckdb::CatalogType::TABLE_MACRO_ENTRY:
        case duckdb::CatalogType::SCHEMA_ENTRY:
        case duckdb::CatalogType::SEQUENCE_ENTRY:
        case duckdb::CatalogType::INDEX_ENTRY:
        case duckdb::CatalogType::TYPE_ENTRY:
            return true;
        default:
            return false;
    }
}

// A SET/RESET that touches only this connection. GLOBAL is refused outright (the
// configuration lock checks a setting's name, not the scope: `SET GLOBAL TimeZone`
// from one template would move every endpoint). A bare SET takes the setting's own
// default scope, which for default_order and others is global, so it must resolve
// to the session - otherwise the template has to say SET SESSION.
std::optional<std::string> RefusedSet(const duckdb::SetStatement& set) {
    const std::string verb = set.set_type == duckdb::SetType::RESET ? "RESET" : "SET";
    const std::string name = set.name.GetIdentifierName();
    switch (set.scope) {
        case duckdb::SetScope::VARIABLE:
        case duckdb::SetScope::SESSION:
        case duckdb::SetScope::LOCAL:
            return std::nullopt;
        case duckdb::SetScope::GLOBAL:
            return verb + " GLOBAL " + name;
        case duckdb::SetScope::AUTOMATIC:
            break;
    }
    const auto lowered = Lowered(name);
    if (lowered == "schema" || lowered == "search_path") {
        return std::nullopt;
    }
    // The same resolution as DuckDB's PhysicalSet::GetSettingScope.
    const auto option = duckdb::DBConfig::GetOptionByName(set.name);
    if (option) {
        bool session = false;
        if (option->set_local != nullptr) {
            session = true;
        } else if (option->set_global == nullptr) {
            session = option->scope == duckdb::SettingScopeTarget::LOCAL_ONLY ||
                      option->scope == duckdb::SettingScopeTarget::LOCAL_DEFAULT;
        }
        if (session) {
            return std::nullopt;
        }
    }
    return verb + " " + name + " without SESSION";
}

// Forward declarations for recursive AST check (write_log spoofing #259).
bool QueryNodeContainsRefusedCall(duckdb::QueryNode& node);
std::optional<std::string> RefusedStatement(duckdb::SQLStatement& statement);

bool ExpressionContainsRefusedCall(const duckdb::ParsedExpression& expr) {
    if (expr.GetExpressionClass() == duckdb::ExpressionClass::FUNCTION) {
        const auto& fn = expr.Cast<duckdb::FunctionExpression>();
        if (Lowered(fn.FunctionName().GetIdentifierName()) == "write_log") {
            return true;
        }
    }
    if (expr.GetExpressionClass() == duckdb::ExpressionClass::SUBQUERY) {
        const auto& subq = expr.Cast<duckdb::SubqueryExpression>();
        if (subq.Subquery() && subq.Subquery()->node &&
            QueryNodeContainsRefusedCall(const_cast<duckdb::QueryNode&>(*subq.Subquery()->node))) {
            return true;
        }
    }
    bool found = false;
    duckdb::ParsedExpressionIterator::EnumerateChildren(
        expr, [&](const duckdb::ParsedExpression& child) {
            if (!found && ExpressionContainsRefusedCall(child)) {
                found = true;
            }
        });
    return found;
}

template <typename MapT>
bool ExpressionMapContainsRefusedCall(const MapT& entries) {
    for (const auto& kv : entries) {
        if (kv.second && ExpressionContainsRefusedCall(*kv.second)) {
            return true;
        }
    }
    return false;
}

template <typename VecT>
bool ExpressionListContainsRefusedCall(const VecT& exprs) {
    for (const auto& expr : exprs) {
        if (expr && ExpressionContainsRefusedCall(*expr)) {
            return true;
        }
    }
    return false;
}

bool ColumnDefinitionContainsRefusedCall(const duckdb::ColumnDefinition& col) {
    if (col.HasDefaultValue() && ExpressionContainsRefusedCall(col.DefaultValue())) {
        return true;
    }
    if (col.HasGeneratedExpression() && ExpressionContainsRefusedCall(col.GeneratedExpression())) {
        return true;
    }
    return false;
}

bool ConstraintContainsRefusedCall(const duckdb::Constraint& constraint) {
    if (constraint.type == duckdb::ConstraintType::CHECK) {
        const auto& check = constraint.Cast<duckdb::CheckConstraint>();
        return check.expression && ExpressionContainsRefusedCall(*check.expression);
    }
    return false;
}

std::optional<std::string> RefusedExpressionCallsInCreate(const duckdb::CreateInfo& info) {
    switch (info.type) {
        case duckdb::CatalogType::TABLE_ENTRY: {
            const auto& table = info.Cast<duckdb::CreateTableInfo>();
            if (table.query && table.query->node && QueryNodeContainsRefusedCall(*table.query->node)) {
                return std::string("write_log");
            }
            for (const auto& col : table.columns.Logical()) {
                if (ColumnDefinitionContainsRefusedCall(col)) {
                    return std::string("write_log");
                }
            }
            for (const auto& constraint : table.constraints) {
                if (constraint && ConstraintContainsRefusedCall(*constraint)) {
                    return std::string("write_log");
                }
            }
            if (ExpressionListContainsRefusedCall(table.partition_keys) ||
                ExpressionListContainsRefusedCall(table.sort_keys) ||
                ExpressionMapContainsRefusedCall(table.options)) {
                return std::string("write_log");
            }
            return std::nullopt;
        }
        case duckdb::CatalogType::VIEW_ENTRY: {
            const auto& view = info.Cast<duckdb::CreateViewInfo>();
            if (view.query && view.query->node && QueryNodeContainsRefusedCall(*view.query->node)) {
                return std::string("write_log");
            }
            return std::nullopt;
        }
        case duckdb::CatalogType::MACRO_ENTRY:
        case duckdb::CatalogType::TABLE_MACRO_ENTRY: {
            const auto& macro = info.Cast<duckdb::CreateMacroInfo>();
            for (const auto& fn : macro.macros) {
                if (!fn) {
                    continue;
                }
                if (ExpressionListContainsRefusedCall(fn->parameters) ||
                    ExpressionMapContainsRefusedCall(fn->default_parameters)) {
                    return std::string("write_log");
                }
                if (fn->type == duckdb::MacroType::SCALAR_MACRO) {
                    const auto& scalar = fn->Cast<duckdb::ScalarMacroFunction>();
                    if (scalar.expression && ExpressionContainsRefusedCall(*scalar.expression)) {
                        return std::string("write_log");
                    }
                } else if (fn->type == duckdb::MacroType::TABLE_MACRO) {
                    const auto& tbl = fn->Cast<duckdb::TableMacroFunction>();
                    if (tbl.query_node && QueryNodeContainsRefusedCall(*tbl.query_node)) {
                        return std::string("write_log");
                    }
                }
            }
            return std::nullopt;
        }
        case duckdb::CatalogType::INDEX_ENTRY: {
            const auto& idx = info.Cast<duckdb::CreateIndexInfo>();
            if (ExpressionListContainsRefusedCall(idx.expressions) ||
                ExpressionListContainsRefusedCall(idx.parsed_expressions)) {
                return std::string("write_log");
            }
            return std::nullopt;
        }
        case duckdb::CatalogType::SCHEMA_ENTRY: {
            const auto& schema = info.Cast<duckdb::CreateSchemaInfo>();
            if (ExpressionMapContainsRefusedCall(schema.options)) {
                return std::string("write_log");
            }
            return std::nullopt;
        }
        case duckdb::CatalogType::TYPE_ENTRY: {
            const auto& type_info = info.Cast<duckdb::CreateTypeInfo>();
            if (type_info.query) {
                return RefusedStatement(*type_info.query);
            }
            return std::nullopt;
        }
        case duckdb::CatalogType::SEQUENCE_ENTRY:
            return std::nullopt;
        default:
            return std::string("CREATE of this object type");
    }
}

std::optional<std::string> RefusedExpressionCallsInAlterTable(const duckdb::AlterTableInfo& alter_table) {
    using duckdb::AlterTableType;
    switch (alter_table.alter_table_type) {
        case AlterTableType::ADD_COLUMN: {
            const auto& add_col = static_cast<const duckdb::AddColumnInfo&>(alter_table);
            if (ColumnDefinitionContainsRefusedCall(add_col.new_column)) {
                return std::string("write_log");
            }
            return std::nullopt;
        }
        case AlterTableType::ADD_FIELD: {
            const auto& add_field = static_cast<const duckdb::AddFieldInfo&>(alter_table);
            if (ColumnDefinitionContainsRefusedCall(add_field.new_field)) {
                return std::string("write_log");
            }
            return std::nullopt;
        }
        case AlterTableType::ALTER_COLUMN_TYPE: {
            const auto& chg = static_cast<const duckdb::ChangeColumnTypeInfo&>(alter_table);
            if (chg.expression && ExpressionContainsRefusedCall(*chg.expression)) {
                return std::string("write_log");
            }
            return std::nullopt;
        }
        case AlterTableType::SET_DEFAULT: {
            const auto& def = static_cast<const duckdb::SetDefaultInfo&>(alter_table);
            if (def.expression && ExpressionContainsRefusedCall(*def.expression)) {
                return std::string("write_log");
            }
            return std::nullopt;
        }
        case AlterTableType::ADD_CONSTRAINT: {
            const auto& add_con = static_cast<const duckdb::AddConstraintInfo&>(alter_table);
            if (add_con.constraint && ConstraintContainsRefusedCall(*add_con.constraint)) {
                return std::string("write_log");
            }
            return std::nullopt;
        }
        case AlterTableType::SET_PARTITIONED_BY: {
            const auto& part = static_cast<const duckdb::SetPartitionedByInfo&>(alter_table);
            if (ExpressionListContainsRefusedCall(part.partition_keys)) {
                return std::string("write_log");
            }
            return std::nullopt;
        }
        case AlterTableType::SET_SORTED_BY: {
            const auto& sort = static_cast<const duckdb::SetSortedByInfo&>(alter_table);
            for (const auto& order : sort.orders) {
                if (order.expression && ExpressionContainsRefusedCall(*order.expression)) {
                    return std::string("write_log");
                }
            }
            return std::nullopt;
        }
        case AlterTableType::SET_TABLE_OPTIONS: {
            const auto& opts = static_cast<const duckdb::SetTableOptionsInfo&>(alter_table);
            if (ExpressionMapContainsRefusedCall(opts.table_options)) {
                return std::string("write_log");
            }
            return std::nullopt;
        }
        case AlterTableType::RENAME_COLUMN:
        case AlterTableType::RENAME_TABLE:
        case AlterTableType::REMOVE_COLUMN:
        case AlterTableType::FOREIGN_KEY_CONSTRAINT:
        case AlterTableType::SET_NOT_NULL:
        case AlterTableType::DROP_NOT_NULL:
        case AlterTableType::SET_COLUMN_COMMENT:
        case AlterTableType::REMOVE_FIELD:
        case AlterTableType::RENAME_FIELD:
        case AlterTableType::RESET_TABLE_OPTIONS:
            return std::nullopt;
        default:
            return std::string("ALTER TABLE");
    }
}

std::optional<std::string> RefusedExpressionCallsInAlter(const duckdb::AlterInfo& alter_info) {
    using duckdb::AlterType;
    switch (alter_info.type) {
        case AlterType::ALTER_TABLE:
            return RefusedExpressionCallsInAlterTable(static_cast<const duckdb::AlterTableInfo&>(alter_info));
        case AlterType::ALTER_VIEW:
        case AlterType::CHANGE_OWNERSHIP:
        case AlterType::SET_COMMENT:
        case AlterType::SET_COLUMN_COMMENT:
            return std::nullopt;
        default:
            return std::string("ALTER of this object type");
    }
}

bool QueryNodeContainsRefusedCall(duckdb::QueryNode& node) {
    bool found = false;
    try {
        duckdb::ParsedExpressionIterator::EnumerateQueryNodeChildren(
            node, [&](duckdb::unique_ptr<duckdb::ParsedExpression>& child) {
                if (!found && child && ExpressionContainsRefusedCall(*child)) {
                    found = true;
                }
            });
    } catch (const std::exception&) {
        // Fail closed on any traversal exception.
        return true;
    }
    return found;
}

std::optional<std::string> RefusedExpressionCallsInStatement(duckdb::SQLStatement& statement) {
    using duckdb::StatementType;
    switch (statement.type) {
        case StatementType::SELECT_STATEMENT: {
            auto& sel = statement.Cast<duckdb::SelectStatement>();
            if (sel.node && QueryNodeContainsRefusedCall(*sel.node)) {
                return std::string("write_log");
            }
            return std::nullopt;
        }
        case StatementType::INSERT_STATEMENT: {
            auto& ins = statement.Cast<duckdb::InsertStatement>();
            if (ins.node && QueryNodeContainsRefusedCall(*ins.node)) {
                return std::string("write_log");
            }
            return std::nullopt;
        }
        case StatementType::UPDATE_STATEMENT: {
            auto& upd = statement.Cast<duckdb::UpdateStatement>();
            if (upd.node && QueryNodeContainsRefusedCall(*upd.node)) {
                return std::string("write_log");
            }
            return std::nullopt;
        }
        case StatementType::DELETE_STATEMENT: {
            auto& del = statement.Cast<duckdb::DeleteStatement>();
            if (del.node && QueryNodeContainsRefusedCall(*del.node)) {
                return std::string("write_log");
            }
            return std::nullopt;
        }
        case StatementType::MERGE_INTO_STATEMENT: {
            auto& merge = statement.Cast<duckdb::MergeIntoStatement>();
            if (merge.node && QueryNodeContainsRefusedCall(*merge.node)) {
                return std::string("write_log");
            }
            return std::nullopt;
        }
        case StatementType::COPY_STATEMENT: {
            auto& copy = statement.Cast<duckdb::CopyStatement>();
            if (copy.info) {
                if (copy.info->select_statement && QueryNodeContainsRefusedCall(*copy.info->select_statement)) {
                    return std::string("write_log");
                }
                if (copy.info->file_path_expression &&
                    ExpressionContainsRefusedCall(*copy.info->file_path_expression)) {
                    return std::string("write_log");
                }
                if (ExpressionMapContainsRefusedCall(copy.info->parsed_options)) {
                    return std::string("write_log");
                }
            }
            return std::nullopt;
        }
        case StatementType::CALL_STATEMENT: {
            auto& call = statement.Cast<duckdb::CallStatement>();
            if (call.function && ExpressionContainsRefusedCall(*call.function)) {
                return std::string("write_log");
            }
            return std::nullopt;
        }
        case StatementType::SET_STATEMENT:
        case StatementType::VARIABLE_SET_STATEMENT: {
            auto& set = statement.Cast<duckdb::SetStatement>();
            if (set.set_type == duckdb::SetType::SET) {
                auto& set_var = static_cast<duckdb::SetVariableStatement&>(set);
                if (set_var.value && ExpressionContainsRefusedCall(*set_var.value)) {
                    return std::string("write_log");
                }
            }
            return std::nullopt;
        }
        case StatementType::EXECUTE_STATEMENT: {
            auto& exec = statement.Cast<duckdb::ExecuteStatement>();
            for (auto& kv : exec.named_values) {
                if (kv.second && ExpressionContainsRefusedCall(*kv.second)) {
                    return std::string("write_log");
                }
            }
            return std::nullopt;
        }
        case StatementType::CREATE_STATEMENT: {
            auto& create = statement.Cast<duckdb::CreateStatement>();
            if (!create.info) {
                return std::nullopt;
            }
            return RefusedExpressionCallsInCreate(*create.info);
        }
        case StatementType::ALTER_STATEMENT: {
            auto& alter = statement.Cast<duckdb::AlterStatement>();
            if (!alter.info) {
                return std::string("ALTER");
            }
            return RefusedExpressionCallsInAlter(*alter.info);
        }
        default:
            return std::nullopt;
    }
}

// The statement of `statement` (or one it wraps) outside the allowlist, or nullopt.
std::optional<std::string> RefusedStatement(duckdb::SQLStatement& statement) {
    using duckdb::StatementType;
    switch (statement.type) {
        case StatementType::SELECT_STATEMENT:
        case StatementType::INSERT_STATEMENT:
        case StatementType::UPDATE_STATEMENT:
        case StatementType::DELETE_STATEMENT:
        case StatementType::MERGE_INTO_STATEMENT:
        case StatementType::COPY_STATEMENT:  // file access is DuckDB's allowed_directories
        case StatementType::CALL_STATEMENT:  // table functions only; CHECKPOINT parses to CALL
        case StatementType::EXECUTE_STATEMENT:  // runs a PREPARE that was itself checked, plus named_values
            return RefusedExpressionCallsInStatement(statement);
        case StatementType::TRANSACTION_STATEMENT:
        case StatementType::VACUUM_STATEMENT:
        case StatementType::ANALYZE_STATEMENT:
        case StatementType::CREATE_FUNC_STATEMENT:
            return std::nullopt;
        case StatementType::CREATE_STATEMENT: {
            const auto& create = statement.Cast<duckdb::CreateStatement>();
            if (create.info && AllowedCatalogType(create.info->type)) {
                return RefusedExpressionCallsInStatement(statement);
            }
            if (create.info && create.info->type == duckdb::CatalogType::SECRET_ENTRY) {
                return std::string("CREATE SECRET");
            }
            return std::string("CREATE of this object type");
        }
        case StatementType::DROP_STATEMENT: {
            const auto& drop = statement.Cast<duckdb::DropStatement>();
            if (drop.info && (AllowedCatalogType(drop.info->type) ||
                              drop.info->type == duckdb::CatalogType::PREPARED_STATEMENT)) {
                return std::nullopt;
            }
            if (drop.info && drop.info->type == duckdb::CatalogType::SECRET_ENTRY) {
                return std::string("DROP SECRET");
            }
            return std::string("DROP of this object type");
        }
        case StatementType::ALTER_STATEMENT: {
            const auto& alter = statement.Cast<duckdb::AlterStatement>();
            if (alter.info && AllowedCatalogType(alter.info->GetCatalogType())) {
                return RefusedExpressionCallsInStatement(statement);
            }
            return std::string("ALTER of this object type");
        }
        case StatementType::SET_STATEMENT:
        case StatementType::VARIABLE_SET_STATEMENT: {
            if (auto refused = RefusedSet(statement.Cast<duckdb::SetStatement>())) {
                return refused;
            }
            return RefusedExpressionCallsInStatement(statement);
        }
        case StatementType::EXPLAIN_STATEMENT: {
            const auto& explain = statement.Cast<duckdb::ExplainStatement>();
            if (!explain.stmt) {
                return std::string("EXPLAIN");
            }
            if (auto inner = RefusedStatement(*explain.stmt)) {
                return "EXPLAIN " + *inner;
            }
            return std::nullopt;
        }
        case StatementType::PREPARE_STATEMENT: {
            const auto& prepare = statement.Cast<duckdb::PrepareStatement>();
            if (!prepare.statement) {
                return std::string("PREPARE");
            }
            if (auto inner = RefusedStatement(*prepare.statement)) {
                return "PREPARE " + *inner;
            }
            return std::nullopt;
        }
        case StatementType::MULTI_STATEMENT: {
            for (const auto& inner : statement.Cast<duckdb::MultiStatement>().statements) {
                if (!inner) {
                    continue;
                }
                if (auto refused = RefusedStatement(*inner)) {
                    return refused;
                }
            }
            return std::nullopt;
        }
        case StatementType::LOAD_STATEMENT:
            return LoadVerb(statement.Cast<duckdb::LoadStatement>().info->load_type);
        case StatementType::PRAGMA_STATEMENT: {
            // IMPORT DATABASE is PRAGMA import_database: it runs <dir>/schema.sql verbatim.
            const auto& pragma = statement.Cast<duckdb::PragmaStatement>();
            return "PRAGMA " + (pragma.info ? pragma.info->name.GetIdentifierName() : std::string());
        }
        case StatementType::ATTACH_STATEMENT:
            return std::string("ATTACH");
        case StatementType::DETACH_STATEMENT:
            return std::string("DETACH");
        case StatementType::EXPORT_STATEMENT:
            return std::string("EXPORT DATABASE");
        case StatementType::COPY_DATABASE_STATEMENT:
            return std::string("COPY FROM DATABASE");
        case StatementType::UPDATE_EXTENSIONS_STATEMENT:
            return std::string("UPDATE EXTENSIONS");
        default:
            return std::string("this statement type");
    }
}

// Rendered SQL that passed, so a template whose text does not change per request
// (every bound parameter is a $n) is parsed once. Bounded; cleared when full.
std::mutex g_approved_mutex;
std::unordered_set<std::string> g_approved;
constexpr std::size_t kMaxApproved = 4096;
constexpr std::size_t kMaxApprovedBytes = 64 * 1024;

}  // namespace

bool ExternalAccessRestricted() {
    return g_external_access_restricted.load(std::memory_order_acquire);
}

void SetExternalAccessRestricted(bool restricted) {
    g_external_access_restricted.store(restricted, std::memory_order_release);
}

std::optional<ExternalAccessFloor> ParseExternalAccessFloor(const std::string& value) {
    if (value == "full") {
        return ExternalAccessFloor::Full;
    }
    if (value == "restricted") {
        return ExternalAccessFloor::Restricted;
    }
    return std::nullopt;
}

const char* ExternalAccessFloorName(ExternalAccessFloor floor) {
    switch (floor) {
        case ExternalAccessFloor::None:
            return "none";
        case ExternalAccessFloor::Full:
            return "full";
        case ExternalAccessFloor::Restricted:
            return "restricted";
    }
    return "none";
}

void SetExternalAccessFloorOverride(std::optional<ExternalAccessFloor> floor) {
    if (!floor.has_value()) {
        g_floor_override.store(-1, std::memory_order_release);
        return;
    }
    g_floor_override.store(static_cast<int>(*floor), std::memory_order_release);
}

bool HasExternalAccessFloorOverride() {
    return g_floor_override.load(std::memory_order_acquire) >= 0;
}

ExternalAccessFloor CurrentExternalAccessFloor() {
    const int override_val = g_floor_override.load(std::memory_order_acquire);
    if (override_val >= 0) {
        return static_cast<ExternalAccessFloor>(override_val);
    }
    const char* env = std::getenv("FLAPI_EXTERNAL_ACCESS_FLOOR");
    if (env == nullptr || *env == '\0') {
        return ExternalAccessFloor::None;
    }
    const auto parsed = ParseExternalAccessFloor(env);
    if (!parsed) {
        throw std::invalid_argument(std::string("invalid FLAPI_EXTERNAL_ACCESS_FLOOR '") + env +
                                    "'; must be one of: full, restricted");
    }
    return *parsed;
}

std::optional<std::string> RefusedTemplateStatement(const std::string& sql) {
    auto parser = duckdb::Parser::GetBuiltinParser();
    try {
        parser.ParseQuery(sql);
    } catch (const std::exception&) {
        // DuckDB cannot run what it cannot parse either - except syntax a loaded
        // extension added, which this parser does not know. Fail closed.
        return std::string("SQL flAPI cannot parse to check");
    }
    for (const auto& statement : parser.statements) {
        if (!statement) {
            continue;
        }
        if (auto refused = RefusedStatement(*statement)) {
            return refused;
        }
    }
    return std::nullopt;
}

void RefuseRestrictedTemplateStatements(const std::string& sql) {
    if (!ExternalAccessRestricted()) {
        return;
    }
    const bool cacheable = sql.size() <= kMaxApprovedBytes;
    if (cacheable) {
        std::lock_guard<std::mutex> lock(g_approved_mutex);
        if (g_approved.count(sql) != 0) {
            return;
        }
    }
    if (const auto what = RefusedTemplateStatement(sql)) {
        throw std::runtime_error(
            *what + " is not allowed in a template: external access is restricted "
                    "(duckdb-hardening.external-access). Templates may query, write tables, COPY within the "
                    "allowed directories and SET SESSION; extensions load and secrets are created at startup "
                    "(duckdb.default-extensions, a connection's `init`).");
    }
    if (cacheable) {
        std::lock_guard<std::mutex> lock(g_approved_mutex);
        if (g_approved.size() >= kMaxApproved) {
            g_approved.clear();
        }
        g_approved.insert(sql);
    }
}

std::string ExtensionUnavailableUnderHardening(const std::string& extension) {
    return "extension '" + extension + "' is not loaded, and cannot be loaded now: external access is "
           "restricted (duckdb-hardening.external-access), which allows extensions to load at startup only. "
           "Load it at startup: LOAD it in a connection's `init`, or list it in duckdb.default-extensions - which "
           "REPLACES the defaults (httpfs, ducklake, fts, json, postgres, sqlite, parquet), so list those too - "
           "or set duckdb-hardening.external-access: full.";
}

std::string ExplainExternalAccessError(const std::string& duckdb_error) {
    if (!ExternalAccessRestricted()) {
        return duckdb_error;
    }
    const bool extension_refused =
        duckdb_error.find("Loading external extensions is disabled") != std::string::npos ||
        duckdb_error.find("automatically install") != std::string::npos ||
        duckdb_error.find("Autoload") != std::string::npos || duckdb_error.find("autoload") != std::string::npos;
    if (!extension_refused) {
        return duckdb_error;
    }
    return duckdb_error + " (flAPI: external access is restricted by duckdb-hardening, so an extension that was "
                          "not loaded at startup cannot be loaded now; LOAD it in a connection's `init`, or list it "
                          "in duckdb.default-extensions together with the defaults it replaces: httpfs, ducklake, "
                          "fts, json, postgres, sqlite, parquet)";
}

}  // namespace flapi
