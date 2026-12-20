#include <catch2/catch_test_macros.hpp>
#include <crow/json.h>

#include "mcp_response_shaper.hpp"

namespace flapi {
namespace test {

namespace {

const std::string kThreeRowsJson = R"([
    {"id": 1, "name": "alice", "salary": 100},
    {"id": 2, "name": "bob",   "salary": 200},
    {"id": 3, "name": "carol", "salary": 300}
])";

} // namespace

TEST_CASE("MCPResponseShaper: default config leaves the data unchanged",
          "[security][mcp][response_shape]") {
    MCPResponseShaper shaper;
    ResponseShape config;  // all defaults
    auto out = shaper.shape(kThreeRowsJson, config);

    auto parsed = crow::json::load(out);
    REQUIRE(parsed);
    REQUIRE(parsed.size() == 3);
    REQUIRE(parsed[0]["name"].s() == std::string("alice"));
    REQUIRE(parsed[2]["salary"].i() == 300);
}

TEST_CASE("MCPResponseShaper: max_rows truncates the array",
          "[security][mcp][response_shape]") {
    MCPResponseShaper shaper;
    ResponseShape config;
    config.max_rows = 2;
    auto out = shaper.shape(kThreeRowsJson, config);

    auto parsed = crow::json::load(out);
    REQUIRE(parsed);
    REQUIRE(parsed.size() == 2);
    REQUIRE(parsed[0]["id"].i() == 1);
    REQUIRE(parsed[1]["id"].i() == 2);
}

TEST_CASE("MCPResponseShaper: redact_columns masks values in every row",
          "[security][mcp][response_shape]") {
    MCPResponseShaper shaper;
    ResponseShape config;
    config.redact_columns = {"salary"};
    auto out = shaper.shape(kThreeRowsJson, config);

    auto parsed = crow::json::load(out);
    REQUIRE(parsed);
    REQUIRE(parsed.size() == 3);
    for (size_t i = 0; i < parsed.size(); ++i) {
        REQUIRE(parsed[i]["salary"].s() == std::string("<redacted>"));
        // Non-redacted columns must survive untouched.
        REQUIRE_FALSE(parsed[i]["name"].s() == std::string("<redacted>"));
    }
}

TEST_CASE("MCPResponseShaper: redact + max_rows compose correctly",
          "[security][mcp][response_shape]") {
    MCPResponseShaper shaper;
    ResponseShape config;
    config.max_rows = 1;
    config.redact_columns = {"salary", "name"};
    auto out = shaper.shape(kThreeRowsJson, config);

    auto parsed = crow::json::load(out);
    REQUIRE(parsed);
    REQUIRE(parsed.size() == 1);
    REQUIRE(parsed[0]["name"].s() == std::string("<redacted>"));
    REQUIRE(parsed[0]["salary"].s() == std::string("<redacted>"));
    // Non-redacted column passes through.
    REQUIRE(parsed[0]["id"].i() == 1);
}

TEST_CASE("MCPResponseShaper: sample=true returns row count + column names only",
          "[security][mcp][response_shape]") {
    MCPResponseShaper shaper;
    ResponseShape config;
    config.sample = true;
    auto out = shaper.shape(kThreeRowsJson, config);

    auto parsed = crow::json::load(out);
    REQUIRE(parsed);
    REQUIRE(parsed.has("row_count"));
    REQUIRE(parsed["row_count"].i() == 3);
    REQUIRE(parsed.has("columns"));
    REQUIRE(parsed["columns"].size() == 3);
    REQUIRE_FALSE(parsed.has("rows"));
    REQUIRE(parsed.has("sampled"));
    REQUIRE(parsed["sampled"].b() == true);
}

TEST_CASE("MCPResponseShaper: sample wins over redact and max_rows",
          "[security][mcp][response_shape]") {
    // When sample is on we never emit row data, so the other knobs are
    // structurally inert. The test pins that contract.
    MCPResponseShaper shaper;
    ResponseShape config;
    config.sample = true;
    config.max_rows = 1;
    config.redact_columns = {"name"};
    auto out = shaper.shape(kThreeRowsJson, config);

    auto parsed = crow::json::load(out);
    REQUIRE(parsed);
    REQUIRE(parsed["row_count"].i() == 3);
    REQUIRE_FALSE(parsed.has("rows"));
}

TEST_CASE("MCPResponseShaper: non-array input is returned unchanged",
          "[security][mcp][response_shape]") {
    // Defensive: handlers that already produced a non-array payload (e.g.
    // dry-run results or empty wrapper objects) must not be corrupted.
    MCPResponseShaper shaper;
    ResponseShape config;
    config.max_rows = 10;
    auto out = shaper.shape(R"({"some":"object"})", config);

    auto parsed = crow::json::load(out);
    REQUIRE(parsed);
    REQUIRE(parsed["some"].s() == std::string("object"));
}

TEST_CASE("MCPResponseShaper: empty array stays empty",
          "[security][mcp][response_shape]") {
    MCPResponseShaper shaper;
    ResponseShape config;
    config.max_rows = 10;
    config.redact_columns = {"anything"};
    auto out = shaper.shape("[]", config);

    auto parsed = crow::json::load(out);
    REQUIRE(parsed);
    REQUIRE(parsed.size() == 0);
}

TEST_CASE("MCPResponseShaper: max_rows of 0 truncates everything",
          "[security][mcp][response_shape]") {
    MCPResponseShaper shaper;
    ResponseShape config;
    config.max_rows = 0;
    auto out = shaper.shape(kThreeRowsJson, config);

    auto parsed = crow::json::load(out);
    REQUIRE(parsed);
    REQUIRE(parsed.size() == 0);
}

TEST_CASE("MCPResponseShaper: redact-columns referring to absent column is a no-op",
          "[security][mcp][response_shape]") {
    // Misconfiguration shouldn't crash or alter the payload structurally.
    MCPResponseShaper shaper;
    ResponseShape config;
    config.redact_columns = {"not_present"};
    auto out = shaper.shape(kThreeRowsJson, config);

    auto parsed = crow::json::load(out);
    REQUIRE(parsed);
    REQUIRE(parsed.size() == 3);
    REQUIRE(parsed[0]["name"].s() == std::string("alice"));
}

TEST_CASE("MCPResponseShaper: preserves input JSON column order (#275)",
          "[security][mcp][response_shape]") {
    const std::string ordered_json = R"([
        {"z_col": 1, "a_col": "alice", "m_col": 100, "b_secret": "s1"},
        {"z_col": 2, "a_col": "bob", "m_col": 200, "b_secret": "s2"}
    ])";
    MCPResponseShaper shaper;

    SECTION("with redact_columns") {
        ResponseShape config;
        config.redact_columns = {"b_secret"};
        const std::string out = shaper.shape(ordered_json, config);
        const auto pos_z = out.find("\"z_col\"");
        const auto pos_a = out.find("\"a_col\"");
        const auto pos_m = out.find("\"m_col\"");
        const auto pos_b = out.find("\"b_secret\"");
        REQUIRE(pos_z != std::string::npos);
        REQUIRE(pos_z < pos_a);
        REQUIRE(pos_a < pos_m);
        REQUIRE(pos_m < pos_b);
    }

    SECTION("with max_rows only") {
        ResponseShape config;
        config.max_rows = 1;
        const std::string out = shaper.shape(ordered_json, config);
        const auto pos_z = out.find("\"z_col\"");
        const auto pos_a = out.find("\"a_col\"");
        const auto pos_m = out.find("\"m_col\"");
        const auto pos_b = out.find("\"b_secret\"");
        REQUIRE(pos_z != std::string::npos);
        REQUIRE(pos_z < pos_a);
        REQUIRE(pos_a < pos_m);
        REQUIRE(pos_m < pos_b);
    }
}

TEST_CASE("MCPResponseShaper: appendRvalueJson serializes all JSON types and preserves nested order",
          "[security][mcp][response_shape]") {
    MCPResponseShaper shaper;
    ResponseShape config;
    config.max_rows = 10;

    SECTION("nested objects, arrays, booleans, null, integers, and floats") {
        const std::string json = R"([
            {
                "z_null": null,
                "y_true": true,
                "x_false": false,
                "w_int": 42,
                "v_neg": -17,
                "u_zero": 0,
                "t_pos_float": 3.25,
                "s_neg_float": -0.5,
                "r_empty_arr": [],
                "q_nested_arr": [1, [true, false, null, "hi"], {"k2": 2, "k1": 1}],
                "p_nested_obj": {"z_in": "last", "a_in": "first", "m_in": 99}
            }
        ])";
        const std::string out = shaper.shape(json, config);
        auto parsed = crow::json::load(out);
        REQUIRE(parsed);
        REQUIRE(parsed.t() == crow::json::type::List);
        REQUIRE(parsed.size() == 1);

        const auto& row = parsed[0];
        REQUIRE(row["z_null"].t() == crow::json::type::Null);
        REQUIRE(row["y_true"].t() == crow::json::type::True);
        REQUIRE(row["x_false"].t() == crow::json::type::False);
        REQUIRE(row["w_int"].i() == 42);
        REQUIRE(row["v_neg"].i() == -17);
        REQUIRE(row["u_zero"].i() == 0);
        REQUIRE(row["t_pos_float"].d() == 3.25);
        REQUIRE(row["s_neg_float"].d() == -0.5);
        REQUIRE(row["r_empty_arr"].t() == crow::json::type::List);
        REQUIRE(row["r_empty_arr"].size() == 0);
        REQUIRE(row["q_nested_arr"].size() == 3);
        REQUIRE(row["q_nested_arr"][0].i() == 1);
        REQUIRE(row["q_nested_arr"][1][0].t() == crow::json::type::True);
        REQUIRE(row["q_nested_arr"][1][1].t() == crow::json::type::False);
        REQUIRE(row["q_nested_arr"][1][2].t() == crow::json::type::Null);
        REQUIRE(std::string(row["q_nested_arr"][1][3].s()) == "hi");
        REQUIRE(row["q_nested_arr"][2]["k2"].i() == 2);
        REQUIRE(row["q_nested_arr"][2]["k1"].i() == 1);
        REQUIRE(std::string(row["p_nested_obj"]["z_in"].s()) == "last");
        REQUIRE(std::string(row["p_nested_obj"]["a_in"].s()) == "first");
        REQUIRE(row["p_nested_obj"]["m_in"].i() == 99);

        // Verify order preservation in top-level and nested objects
        REQUIRE(out.find("\"z_null\"") < out.find("\"y_true\""));
        REQUIRE(out.find("\"y_true\"") < out.find("\"x_false\""));
        REQUIRE(out.find("\"p_nested_obj\"") != std::string::npos);
        REQUIRE(out.find("\"z_in\"") < out.find("\"a_in\""));
        REQUIRE(out.find("\"a_in\"") < out.find("\"m_in\""));
        REQUIRE(out.find("\"k2\"") < out.find("\"k1\""));
        REQUIRE(out.find("[]") != std::string::npos);
    }

    SECTION("non-object array elements pass through appendRvalueJson directly") {
        config.redact_columns = {"secret"};
        const std::string out = shaper.shape(R"([1, "two", true, false, null, [3, 4]])", config);
        auto parsed = crow::json::load(out);
        REQUIRE(parsed);
        REQUIRE(parsed.size() == 6);
        REQUIRE(parsed[0].i() == 1);
        REQUIRE(std::string(parsed[1].s()) == "two");
        REQUIRE(parsed[2].t() == crow::json::type::True);
        REQUIRE(parsed[3].t() == crow::json::type::False);
        REQUIRE(parsed[4].t() == crow::json::type::Null);
        REQUIRE(parsed[5].size() == 2);
    }

    SECTION("sample=true on empty array and non-object array") {
        ResponseShape sample_cfg;
        sample_cfg.sample = true;

        auto empty_out = crow::json::load(shaper.shape("[]", sample_cfg));
        REQUIRE(empty_out);
        REQUIRE(empty_out["sampled"].b() == true);
        REQUIRE(empty_out["row_count"].i() == 0);
        REQUIRE(empty_out["columns"].size() == 0);

        auto scalar_out = crow::json::load(shaper.shape("[1, 2, 3]", sample_cfg));
        REQUIRE(scalar_out);
        REQUIRE(scalar_out["sampled"].b() == true);
        REQUIRE(scalar_out["row_count"].i() == 3);
        REQUIRE(scalar_out["columns"].size() == 0);
    }

    SECTION("malformed JSON and primitives pass through unchanged") {
        REQUIRE(shaper.shape("{not json", config) == "{not json");
        REQUIRE(shaper.shape("42", config) == "42");
        REQUIRE(shaper.shape("\"hello\"", config) == "\"hello\"");
    }
}

TEST_CASE("MCPResponseShaper: appendJsonString escapes quotes, backslashes, and control chars",
          "[security][mcp][response_shape]") {
    MCPResponseShaper shaper;
    ResponseShape config;
    config.max_rows = 10;

    SECTION("named escapes and quotes/backslashes") {
        const std::string input =
            R"([{"quote":"a\"b","slash":"c\\d","bs":"e\bf","ff":"g\fh","nl":"i\nj","cr":"k\rl","tab":"m\tn"}])";
        const std::string out = shaper.shape(input, config);
        REQUIRE(out.find(R"("a\"b")") != std::string::npos);
        REQUIRE(out.find(R"("c\\d")") != std::string::npos);
        REQUIRE(out.find(R"("e\bf")") != std::string::npos);
        REQUIRE(out.find(R"("g\fh")") != std::string::npos);
        REQUIRE(out.find(R"("i\nj")") != std::string::npos);
        REQUIRE(out.find(R"("k\rl")") != std::string::npos);
        REQUIRE(out.find(R"("m\tn")") != std::string::npos);
        auto parsed = crow::json::load(out);
        REQUIRE(parsed);
        REQUIRE(std::string(parsed[0]["quote"].s()) == "a\"b");
        REQUIRE(std::string(parsed[0]["slash"].s()) == "c\\d");
        REQUIRE(std::string(parsed[0]["bs"].s()) == "e\bf");
        REQUIRE(std::string(parsed[0]["ff"].s()) == "g\fh");
        REQUIRE(std::string(parsed[0]["nl"].s()) == "i\nj");
        REQUIRE(std::string(parsed[0]["cr"].s()) == "k\rl");
        REQUIRE(std::string(parsed[0]["tab"].s()) == "m\tn");
    }

    SECTION("arbitrary control characters u0000-u001f are escaped as \\u00xx") {
        const std::string input =
            R"([{"nul":"\u0000","soh":"\u0001","bel":"\u0007","esc":"\u001b","us":"\u001f"}])";
        const std::string out = shaper.shape(input, config);
        REQUIRE(out.find(R"(\u0001)") != std::string::npos);
        REQUIRE(out.find(R"(\u0007)") != std::string::npos);
        REQUIRE(out.find(R"(\u001b)") != std::string::npos);
        REQUIRE(out.find(R"(\u001f)") != std::string::npos);
        // NUL byte check: if crow decoded \u0000 into a NUL byte, appendJsonString must emit \u0000
        REQUIRE(out.find('\0') == std::string::npos);
        auto parsed = crow::json::load(out);
        REQUIRE(parsed);
        // Check keys with all remaining control chars 0x02..0x1e
        for (unsigned int code = 0x01; code < 0x20; ++code) {
            if (code == '\b' || code == '\f' || code == '\n' || code == '\r' || code == '\t') {
                continue;
            }
            char hex[8];
            std::snprintf(hex, sizeof(hex), "%04x", code);
            const std::string row_json = std::string(R"([{"c":"\u)") + hex + R"("}])";
            const std::string shaped = shaper.shape(row_json, config);
            INFO("code=" << hex << " shaped=" << shaped);
            REQUIRE(shaped.find(std::string("\\u") + hex) != std::string::npos);
            REQUIRE(crow::json::load(shaped));
        }
    }

    SECTION("keys containing special characters are also escaped") {
        const std::string input = R"([{"key\"with\\slash\n":"val"}])";
        const std::string out = shaper.shape(input, config);
        REQUIRE(out.find(R"("key\"with\\slash\n":"val")") != std::string::npos);
        REQUIRE(crow::json::load(out));
    }
}

} // namespace test
} // namespace flapi
