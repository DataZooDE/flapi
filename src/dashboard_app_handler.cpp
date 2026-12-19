#include "dashboard_app_handler.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <sstream>
#include <stdexcept>
#include <vector>

#include "database_manager.hpp"

namespace flapi {

namespace {

std::string stripEmbedPrefix(std::string path) {
    static constexpr const char kEmbedPrefix[] = "embed://";
    if (path.rfind(kEmbedPrefix, 0) == 0) {
        path.erase(0, sizeof(kEmbedPrefix) - 1);
    }
    return path;
}

std::string joinVirtualPath(const std::string& base, const std::string& rel) {
    std::string clean_base = stripEmbedPrefix(base);
    while (!clean_base.empty() && clean_base.back() == '/') {
        clean_base.pop_back();
    }
    if (clean_base.empty()) {
        return rel;
    }
    return clean_base + "/" + rel;
}

bool decodeHexDigit(char c, int& out) {
    if (c >= '0' && c <= '9') {
        out = c - '0';
        return true;
    }
    if (c >= 'a' && c <= 'f') {
        out = 10 + (c - 'a');
        return true;
    }
    if (c >= 'A' && c <= 'F') {
        out = 10 + (c - 'A');
        return true;
    }
    return false;
}

bool sanitizeRelativeAssetPath(const std::string& raw, std::string& clean_out) {
    if (raw.empty() || raw.size() > 512) {
        return false;
    }
    std::string decoded;
    decoded.reserve(raw.size());
    for (std::size_t i = 0; i < raw.size(); ++i) {
        const char ch = raw[i];
        if (ch == '\0' || ch == '\\' || static_cast<unsigned char>(ch) < 0x20) {
            return false;
        }
        if (ch == '%') {
            if (i + 2 >= raw.size()) {
                return false;
            }
            int hi = 0;
            int lo = 0;
            if (!decodeHexDigit(raw[i + 1], hi) || !decodeHexDigit(raw[i + 2], lo)) {
                return false;
            }
            const unsigned char byte = static_cast<unsigned char>((hi << 4) | lo);
            if (byte == 0 || byte == '\\' || byte < 0x20) {
                return false;
            }
            decoded.push_back(static_cast<char>(byte));
            i += 2;
        } else {
            decoded.push_back(ch);
        }
    }

    if (decoded.empty() || decoded.front() == '/' || decoded.back() == '/') {
        return false;
    }

    std::vector<std::string> segments;
    std::size_t start = 0;
    while (start <= decoded.size()) {
        const std::size_t slash = decoded.find('/', start);
        const std::string seg = (slash == std::string::npos)
                                    ? decoded.substr(start)
                                    : decoded.substr(start, slash - start);
        if (seg.empty() || seg == "." || seg == ".." || seg.find(':') != std::string::npos) {
            return false;
        }
        segments.push_back(seg);
        if (slash == std::string::npos) {
            break;
        }
        start = slash + 1;
    }
    if (segments.empty()) {
        return false;
    }

    std::ostringstream oss;
    for (std::size_t i = 0; i < segments.size(); ++i) {
        if (i > 0) {
            oss << '/';
        }
        oss << segments[i];
    }
    clean_out = oss.str();
    return true;
}

bool isValidHostValue(const std::string& host) {
    if (host.empty() || host.size() > 255) {
        return false;
    }
    for (unsigned char c : host) {
        const bool ok = std::isalnum(c) || c == '.' || c == ':' || c == '-' || c == '[' || c == ']';
        if (!ok) {
            return false;
        }
    }
    return true;
}

std::string escapeJsonForHtmlScript(std::string json) {
    // Prevent `</script>` and HTML comment breakout inside <script type="application/json">.
    std::string out;
    out.reserve(json.size() + 16);
    for (char c : json) {
        if (c == '<') {
            out += "\\u003c";
        } else if (c == '>') {
            out += "\\u003e";
        } else if (c == '&') {
            out += "\\u0026";
        } else {
            out += c;
        }
    }
    return out;
}

std::string escapeHtmlAttr(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&#39;"; break;
            default: out += c; break;
        }
    }
    return out;
}

}  // namespace

UiAssetsManifest DashboardAppHandler::loadManifest(const std::string& ui_assets_dir,
                                                   IFileProvider& file_provider) {
    if (ui_assets_dir.empty()) {
        throw std::runtime_error("Dashboard UI assets directory path is empty");
    }
    const std::string manifest_path = joinVirtualPath(ui_assets_dir, "manifest.json");
    if (!file_provider.FileExists(manifest_path)) {
        throw std::runtime_error("Dashboard UI assets manifest.json not found at '" + manifest_path + "'");
    }
    const std::string raw = file_provider.ReadFile(manifest_path);
    auto parsed = crow::json::load(raw);
    if (!parsed || parsed.t() != crow::json::type::Object) {
        throw std::runtime_error("Dashboard UI assets manifest.json is not a valid JSON object: '" +
                                 manifest_path + "'");
    }
    if (!parsed.has("version") || parsed["version"].t() != crow::json::type::String) {
        throw std::runtime_error("Dashboard UI assets manifest.json missing string 'version': '" +
                                 manifest_path + "'");
    }
    UiAssetsManifest manifest;
    manifest.version = std::string(parsed["version"].s());
    if (manifest.version.empty()) {
        throw std::runtime_error("Dashboard UI assets manifest.json has empty 'version': '" +
                                 manifest_path + "'");
    }
    if (parsed.has("entry") && parsed["entry"].t() == crow::json::type::String) {
        manifest.entry = std::string(parsed["entry"].s());
    }
    return manifest;
}

void DashboardAppHandler::verifyAssetVersionMatch(const std::string& manifest_version,
                                                  const std::string& contract_version,
                                                  const std::string& contract_source) {
    if (manifest_version.empty()) {
        return;
    }
    if (manifest_version != contract_version) {
        throw std::runtime_error(
            "Dashboard UI assets manifest version '" + manifest_version +
            "' does not match " + contract_source + " version '" + contract_version + "'");
    }
}

std::string DashboardAppHandler::queryExtensionVersion(DatabaseManager& db_manager) {
    duckdb_connection conn = db_manager.getConnection();
    struct ConnGuard {
        duckdb_connection c;
        ~ConnGuard() {
            if (c) {
                duckdb_disconnect(&c);
            }
        }
    } guard{conn};

    duckdb_result fn_res;
    if (duckdb_query(
            conn,
            "SELECT function_name FROM duckdb_functions() WHERE function_name = 'anofox_visualization_version' LIMIT 1;",
            &fn_res) != DuckDBSuccess) {
        duckdb_destroy_result(&fn_res);
        return "";
    }
    const bool has_fn = duckdb_row_count(&fn_res) > 0;
    duckdb_destroy_result(&fn_res);
    if (!has_fn) {
        return "";
    }

    duckdb_result ver_res;
    if (duckdb_query(conn, "SELECT anofox_visualization_version() AS version;", &ver_res) != DuckDBSuccess) {
        const char* err = duckdb_result_error(&ver_res);
        std::string msg = err ? err : "failed to query anofox_visualization_version()";
        duckdb_destroy_result(&ver_res);
        throw std::runtime_error(msg);
    }
    std::string version;
    if (duckdb_row_count(&ver_res) > 0 && duckdb_column_count(&ver_res) > 0 &&
        !duckdb_value_is_null(&ver_res, 0, 0)) {
        char* raw = duckdb_value_varchar(&ver_res, 0, 0);
        if (raw) {
            version = raw;
            duckdb_free(raw);
        }
    }
    duckdb_destroy_result(&ver_res);
    return version;
}

std::string DashboardAppHandler::contentTypeForAsset(const std::string& asset_path) {
    std::string ext = std::filesystem::path(asset_path).extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    if (ext == ".js" || ext == ".mjs") {
        return "application/javascript; charset=utf-8";
    }
    if (ext == ".wasm") {
        return "application/wasm";
    }
    if (ext == ".css") {
        return "text/css; charset=utf-8";
    }
    if (ext == ".html" || ext == ".htm") {
        return "text/html; charset=utf-8";
    }
    if (ext == ".json" || ext == ".map") {
        return "application/json; charset=utf-8";
    }
    if (ext == ".svg") {
        return "image/svg+xml";
    }
    if (ext == ".png") {
        return "image/png";
    }
    if (ext == ".woff2") {
        return "font/woff2";
    }
    return "application/octet-stream";
}

UiAssetResponse DashboardAppHandler::resolveAsset(const std::string& ui_assets_dir,
                                                  const std::string& expected_version,
                                                  const std::string& requested_version,
                                                  const std::string& asset_path,
                                                  IFileProvider& file_provider) {
    UiAssetResponse res;
    if (ui_assets_dir.empty() || expected_version.empty() || requested_version != expected_version) {
        return res;
    }

    std::string clean_rel;
    if (!sanitizeRelativeAssetPath(asset_path, clean_rel)) {
        return res;
    }

    if (FileProviderFactory::GetBundleContents() != nullptr) {
        auto bundle = FileProviderFactory::GetBundleContents();
        std::string prefix = stripEmbedPrefix(ui_assets_dir);
        while (prefix.size() >= 2 && prefix[0] == '.' && prefix[1] == '/') {
            prefix.erase(0, 2);
        }
        if (!prefix.empty() && prefix.front() == '/') {
            prefix.erase(0, 1);
        }
        while (!prefix.empty() && prefix.back() == '/') {
            prefix.pop_back();
        }
        const std::string key = prefix.empty() ? clean_rel : (prefix + "/" + clean_rel);
        auto it = bundle->find(key);
        if (it == bundle->end()) {
            return res;
        }
        res.found = true;
        res.content_type = contentTypeForAsset(clean_rel);
        res.body.assign(reinterpret_cast<const char*>(it->second.data()), it->second.size());
        return res;
    }

    if (!file_provider.IsRemotePath(ui_assets_dir)) {
        std::error_code ec;
        const std::filesystem::path root = std::filesystem::weakly_canonical(std::filesystem::path(ui_assets_dir), ec);
        if (ec || !std::filesystem::is_directory(root, ec)) {
            return res;
        }
        const std::filesystem::path rel_fs(clean_rel);
        std::filesystem::path cur = root;
        for (const auto& part : rel_fs) {
            cur /= part;
            if (std::filesystem::is_symlink(cur, ec)) {
                return res;
            }
        }
        const std::filesystem::path target = std::filesystem::weakly_canonical(root / rel_fs, ec);
        const std::filesystem::path rel_check = target.lexically_relative(root);
        if (ec || rel_check.empty() || *rel_check.begin() == ".." ||
            !std::filesystem::is_regular_file(target, ec)) {
            return res;
        }
        res.body = file_provider.ReadFile(target.string());
        res.found = true;
        res.content_type = contentTypeForAsset(clean_rel);
        return res;
    }

    const std::string full = joinVirtualPath(ui_assets_dir, clean_rel);
    if (!file_provider.FileExists(full)) {
        return res;
    }
    res.body = file_provider.ReadFile(full);
    res.found = true;
    res.content_type = contentTypeForAsset(clean_rel);
    return res;
}

std::string DashboardAppHandler::buildSelfOrigin(const std::string& forwarded_proto,
                                                 const std::string& host_header,
                                                 int http_port,
                                                 bool https_enabled) {
    std::string proto = https_enabled ? "https" : "http";
    if (!forwarded_proto.empty()) {
        std::string lower = forwarded_proto;
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        if (lower == "http" || lower == "https") {
            proto = lower;
        }
    }
    const std::string host = isValidHostValue(host_header)
                                 ? host_header
                                 : ("127.0.0.1:" + std::to_string(http_port));
    return proto + "://" + host;
}

std::string DashboardAppHandler::buildSelfOriginFromRequest(const crow::request& req,
                                                            int http_port,
                                                            bool https_enabled) {
    return buildSelfOrigin(req.get_header_value("X-Forwarded-Proto"),
                           req.get_header_value("Host"),
                           http_port,
                           https_enabled);
}

crow::json::wvalue DashboardAppHandler::buildUiResourceMeta(const std::string& self_origin) {
    crow::json::wvalue meta;
    crow::json::wvalue resource_domains = crow::json::wvalue::list();
    resource_domains[0] = self_origin;
    crow::json::wvalue connect_domains = crow::json::wvalue::list();
    connect_domains[0] = self_origin;
    meta["ui"]["csp"]["resourceDomains"] = std::move(resource_domains);
    meta["ui"]["csp"]["connectDomains"] = std::move(connect_domains);
    return meta;
}

std::string DashboardAppHandler::renderUiShellHtml(const DashboardConfig& dashboard,
                                                   const std::string& self_origin,
                                                   const std::string& assets_version) {
    const std::string version = assets_version.empty()
                                    ? (dashboard.plan.version.empty() ? "1.0" : dashboard.plan.version)
                                    : assets_version;
    const std::string base_assets_url = self_origin + "/ui-assets/" + version;
    const std::string app_js_url = base_assets_url + "/app.js";
    const std::string wasm_url = base_assets_url + "/renderer.wasm";
    const std::string css_url = base_assets_url + "/theme.css";

    auto spec_r = crow::json::load(serializeDescribingResourceJson(dashboard));
    crow::json::wvalue bootstrap = spec_r ? crow::json::wvalue(spec_r) : crow::json::wvalue::object();
    bootstrap["assetsBaseUrl"] = base_assets_url;
    bootstrap["rendererWasmUrl"] = wasm_url;
    bootstrap["version"] = version;
    const std::string safe_bootstrap = escapeJsonForHtmlScript(bootstrap.dump());
    const std::string title_text = escapeHtmlAttr(dashboard.plan.tabs.empty() || dashboard.plan.tabs.front().title.empty()
                                                      ? dashboard.id
                                                      : dashboard.plan.tabs.front().title);

    std::ostringstream html;
    html << "<!DOCTYPE html>\n"
         << "<html lang=\"en\">\n"
         << "<head>\n"
         << "  <meta charset=\"utf-8\">\n"
         << "  <meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n"
         << "  <title>" << title_text << "</title>\n"
         << "  <link rel=\"stylesheet\" href=\"" << escapeHtmlAttr(css_url) << "\">\n"
         << "  <link rel=\"preload\" href=\"" << escapeHtmlAttr(wasm_url) << "\" as=\"fetch\" crossorigin>\n"
         << "</head>\n"
         << "<body>\n"
         << "  <div id=\"flapi-dashboard-root\" data-dashboard=\"" << escapeHtmlAttr(dashboard.id) << "\"></div>\n"
         << "  <script id=\"flapi-dashboard-bootstrap\" type=\"application/json\">" << safe_bootstrap << "</script>\n"
         << "  <script>\n"
         << "(function() {\n"
         << "  const spec = JSON.parse(document.getElementById('flapi-dashboard-bootstrap').textContent);\n"
         << "  const state = {\n"
         << "    dashboard: spec.id,\n"
         << "    view: { tab: (spec.tabs[0] && spec.tabs[0].id) || '', vars: {}, selection: {} },\n"
         << "    nextRpcId: 1,\n"
         << "    pending: new Map(),\n"
         << "    wasmBlocked: false\n"
         << "  };\n"
         << "  for (const v of (spec.vars || [])) {\n"
         << "    if (Object.prototype.hasOwnProperty.call(v, 'default')) state.view.vars[v.name] = v.default;\n"
         << "  }\n"
         << "  function postToHost(method, params) {\n"
         << "    const id = state.nextRpcId++;\n"
         << "    const msg = { jsonrpc: '2.0', id: id, method: method, params: params || {} };\n"
         << "    window.parent.postMessage(msg, '*');\n"
         << "    return new Promise((resolve, reject) => state.pending.set(id, { resolve: resolve, reject: reject }));\n"
         << "  }\n"
         << "  function callMcpTool(name, args) {\n"
         << "    return postToHost('tools/call', { name: name, arguments: args });\n"
         << "  }\n"
         << "  function emitModelContext(visiblePanels) {\n"
         << "    const maxBytes = (spec.model_context_schema && spec.model_context_schema.max_bytes) || 4096;\n"
         << "    const payload = { dashboard: state.dashboard, view: state.view, visible_panels: visiblePanels || [] };\n"
         << "    const encoded = JSON.stringify(payload);\n"
         << "    if (encoded.length <= maxBytes) {\n"
         << "      window.parent.postMessage({ jsonrpc: '2.0', method: 'ui/update-model-context', params: payload }, '*');\n"
         << "    } else {\n"
         << "      const trimmed = {\n"
         << "        dashboard: state.dashboard,\n"
         << "        view: state.view,\n"
         << "        visible_panels: (visiblePanels || []).map((p) => ({ name: p.name, title: p.title }))\n"
         << "      };\n"
         << "      window.parent.postMessage({ jsonrpc: '2.0', method: 'ui/update-model-context', params: trimmed }, '*');\n"
         << "    }\n"
         << "  }\n"
         << "  async function refreshVisiblePanels() {\n"
         << "    const activeTab = (spec.tabs || []).find((t) => t.id === state.view.tab) || (spec.tabs || [])[0];\n"
         << "    if (!activeTab) return;\n"
         << "    const summaries = [];\n"
         << "    for (const panel of (activeTab.panels || [])) {\n"
         << "      const result = await callMcpTool('dashboard_panel', {\n"
         << "        dashboard: state.dashboard,\n"
         << "        panel: panel.name,\n"
         << "        view: state.view\n"
         << "      });\n"
         << "      const sc = result && result.structuredContent;\n"
         << "      if (typeof window.__flapiRenderPanel === 'function') {\n"
         << "        window.__flapiRenderPanel(panel, sc, state);\n"
         << "      } else if (state.wasmBlocked && typeof window.__flapiRenderSvgFallback === 'function') {\n"
         << "        window.__flapiRenderSvgFallback(panel, sc, state);\n"
         << "      }\n"
         << "      summaries.push({ name: panel.name, title: panel.title });\n"
         << "    }\n"
         << "    emitModelContext(summaries);\n"
         << "  }\n"
         << "  async function applyView(nextView) {\n"
         << "    const res = await callMcpTool('set_dashboard_view', { dashboard: state.dashboard, view: nextView });\n"
         << "    if (res && res.structuredContent && res.structuredContent.view) {\n"
         << "      state.view = res.structuredContent.view;\n"
         << "    }\n"
         << "    await refreshVisiblePanels();\n"
         << "  }\n"
         << "  window.addEventListener('message', (ev) => {\n"
         << "    const msg = ev.data;\n"
         << "    if (!msg || typeof msg !== 'object') return;\n"
         << "    if (msg.id && state.pending.has(msg.id)) {\n"
         << "      const entry = state.pending.get(msg.id);\n"
         << "      state.pending.delete(msg.id);\n"
         << "      if (msg.error) entry.reject(msg.error); else entry.resolve(msg.result);\n"
         << "      return;\n"
         << "    }\n"
         << "    if (msg.method === 'ui/notifications/tool-result' && msg.params && msg.params.structuredContent) {\n"
         << "      const sc = msg.params.structuredContent;\n"
         << "      if (sc.view) {\n"
         << "        state.view = sc.view;\n"
         << "        refreshVisiblePanels();\n"
         << "      }\n"
         << "    }\n"
         << "  });\n"
         << "  window.__flapiDashboardApp = {\n"
         << "    spec: spec,\n"
         << "    state: state,\n"
         << "    callTool: callMcpTool,\n"
         << "    applyView: applyView,\n"
         << "    emitModelContext: emitModelContext,\n"
         << "    refreshVisiblePanels: refreshVisiblePanels\n"
         << "  };\n"
         << "  postToHost('ui/initialize', { appInfo: { name: 'flapi-dashboard', version: spec.version } }).catch(() => {});\n"
         << "})();\n"
         << "  </script>\n"
         << "  <script defer src=\"" << escapeHtmlAttr(app_js_url) << "\"></script>\n"
         << "</body>\n"
         << "</html>\n";
    return html.str();
}

}  // namespace flapi
