#include "sql_utils.hpp"
#include <algorithm>
#include <cctype>

namespace flapi {

namespace {

enum class SqlTokenKind {
    NormalChar,
    Comment,
    Literal,
    Semicolon,
};

template <typename Callback>
void scanSqlLexical(const std::string& sql, Callback&& onSegment) {
    bool inSingleQuote = false;
    bool inDoubleQuote = false;
    bool inDollarQuote = false;
    std::string dollarTag;

    for (std::size_t i = 0; i < sql.size(); ++i) {
        const char c = sql[i];

        if (!inSingleQuote && !inDoubleQuote && !inDollarQuote) {
            if (c == '-' && i + 1 < sql.size() && sql[i + 1] == '-') {
                std::size_t end = sql.find('\n', i + 2);
                std::size_t stop = (end == std::string::npos) ? sql.size() : end;
                onSegment(SqlTokenKind::Comment, sql.substr(i, stop - i));
                i = stop - 1;
                continue;
            }
            if (c == '/' && i + 1 < sql.size() && sql[i + 1] == '*') {
                std::size_t start = i;
                std::size_t depth = 1;
                i += 2;
                while (i < sql.size() && depth > 0) {
                    if (sql[i] == '/' && i + 1 < sql.size() && sql[i + 1] == '*') {
                        ++depth;
                        i += 2;
                    } else if (sql[i] == '*' && i + 1 < sql.size() && sql[i + 1] == '/') {
                        --depth;
                        i += 2;
                    } else {
                        ++i;
                    }
                }
                onSegment(SqlTokenKind::Comment, sql.substr(start, i - start));
                --i;  // loop increments i
                continue;
            }
        }

        // Handle dollar-quoting ($tag$...$tag$ or $$...$$)
        if (!inSingleQuote && !inDoubleQuote && c == '$') {
            std::size_t tagEnd = sql.find('$', i + 1);
            if (tagEnd != std::string::npos) {
                std::string potentialTag = sql.substr(i, tagEnd - i + 1);
                bool validTag = (potentialTag.size() == 2 ||
                                 !std::isdigit(static_cast<unsigned char>(potentialTag[1])));
                if (validTag) {
                    for (std::size_t j = 1; j < potentialTag.size() - 1; ++j) {
                        char tc = potentialTag[j];
                        if (!std::isalnum(static_cast<unsigned char>(tc)) && tc != '_') {
                            validTag = false;
                            break;
                        }
                    }
                }

                if (validTag) {
                    if (inDollarQuote && potentialTag == dollarTag) {
                        inDollarQuote = false;
                        onSegment(SqlTokenKind::Literal, potentialTag);
                        i = tagEnd;
                        continue;
                    } else if (!inDollarQuote) {
                        inDollarQuote = true;
                        dollarTag = potentialTag;
                        onSegment(SqlTokenKind::Literal, potentialTag);
                        i = tagEnd;
                        continue;
                    }
                }
            }
            onSegment(inDollarQuote ? SqlTokenKind::Literal : SqlTokenKind::NormalChar, std::string(1, c));
            continue;
        }

        // Handle single quotes (with '' escape)
        if (!inDoubleQuote && !inDollarQuote && c == '\'') {
            if (inSingleQuote && i + 1 < sql.size() && sql[i + 1] == '\'') {
                onSegment(SqlTokenKind::Literal, "''");
                ++i;
                continue;
            }
            inSingleQuote = !inSingleQuote;
            onSegment(SqlTokenKind::Literal, "'");
            continue;
        }

        // Handle double quotes (with "" escape)
        if (!inSingleQuote && !inDollarQuote && c == '"') {
            if (inDoubleQuote && i + 1 < sql.size() && sql[i + 1] == '"') {
                onSegment(SqlTokenKind::Literal, "\"\"");
                ++i;
                continue;
            }
            inDoubleQuote = !inDoubleQuote;
            onSegment(SqlTokenKind::Literal, "\"");
            continue;
        }

        if (inSingleQuote || inDoubleQuote || inDollarQuote) {
            onSegment(SqlTokenKind::Literal, std::string(1, c));
        } else if (c == ';') {
            onSegment(SqlTokenKind::Semicolon, ";");
        } else {
            onSegment(SqlTokenKind::NormalChar, std::string(1, c));
        }
    }
}

}  // namespace

std::string trimSqlString(const std::string& str) {
    const auto start = std::find_if_not(str.begin(), str.end(),
        [](unsigned char ch) { return std::isspace(ch); });
    const auto end = std::find_if_not(str.rbegin(), str.rend(),
        [](unsigned char ch) { return std::isspace(ch); }).base();

    if (start >= end) {
        return "";
    }
    return std::string(start, end);
}

std::vector<std::string> splitSqlStatements(const std::string& query) {
    std::vector<std::string> statements;
    std::string current;
    bool meaningful = false;

    scanSqlLexical(query, [&](SqlTokenKind kind, const std::string& text) {
        if (kind == SqlTokenKind::Semicolon) {
            if (meaningful) {
                std::string trimmed = trimSqlString(current);
                if (!trimmed.empty()) {
                    statements.push_back(std::move(trimmed));
                }
            }
            current.clear();
            meaningful = false;
            return;
        }
        if (kind == SqlTokenKind::Literal) {
            meaningful = true;
        } else if (kind == SqlTokenKind::NormalChar && !text.empty() &&
                   !std::isspace(static_cast<unsigned char>(text[0]))) {
            meaningful = true;
        }
        current += text;
    });

    if (meaningful) {
        std::string trimmed = trimSqlString(current);
        if (!trimmed.empty()) {
            statements.push_back(std::move(trimmed));
        }
    }

    return statements;
}

std::size_t countSqlPlaceholders(const std::string& statement) {
    std::size_t count = 0;
    scanSqlLexical(statement, [&](SqlTokenKind kind, const std::string& text) {
        if (kind == SqlTokenKind::NormalChar && text == "?") {
            ++count;
        }
    });
    return count;
}

namespace sql {

std::string EscapeSqlLiteral(const std::string& value) {
    // Doubling is the whole of SQL string escaping. These literals are built
    // by us, but the values inside them - a cursor watermark, a table name, a
    // configured interval - come from upstream data or user config.
    std::string out;
    out.reserve(value.size());
    for (const char c : value) {
        if (c == '\'') {
            out += "''";
        } else {
            out += c;
        }
    }
    return out;
}

std::string QuoteIdentifier(const std::string& name) {
    std::string out = "\"";
    for (const char c : name) {
        // Doubling, not tripling: appending "" and then falling through to
        // append the character again produced three quotes and invalid SQL
        // for any legitimately quoted identifier containing one.
        if (c == '"') {
            out += "\"\"";
        } else {
            out += c;
        }
    }
    out += '"';
    return out;
}

} // namespace sql
} // namespace flapi
