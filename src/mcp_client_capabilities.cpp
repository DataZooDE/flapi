#include "include/mcp_client_capabilities.hpp"
#include <algorithm>

namespace flapi {

MCPClientCapabilities MCPClientCapabilitiesDetector::detectFromInitialize(const crow::json::wvalue& params) {
    MCPClientCapabilities capabilities;

    if (params.t() != crow::json::type::Object) {
        return capabilities;
    }

    // Extract capabilities from the params
    if (params.count("capabilities") > 0) {
        auto caps_obj = params["capabilities"];

        if (caps_obj.t() == crow::json::type::Object) {
            // Extract sampling capability
            capabilities.supports_sampling = extractBooleanCapability(caps_obj, "sampling");

            // Extract roots capability
            capabilities.supports_roots = extractBooleanCapability(caps_obj, "roots");

            // Extract supported protocols
            capabilities.supported_protocols = extractSupportedProtocols(caps_obj);

            // Extract MCP Apps (`io.modelcontextprotocol/ui`) extension
            auto caps_r = crow::json::load(caps_obj.dump());
            if (caps_r) {
                capabilities.supports_mcp_app = hasMcpAppExtension(caps_r);
            }
        }
    }

    return capabilities;
}

bool MCPClientCapabilitiesDetector::hasMcpAppExtension(const crow::json::rvalue& capabilities) {
    if (!capabilities || capabilities.t() != crow::json::type::Object) {
        return false;
    }
    if (!capabilities.has("extensions") || capabilities["extensions"].t() != crow::json::type::Object) {
        return false;
    }
    const auto& exts = capabilities["extensions"];
    if (!exts.has("io.modelcontextprotocol/ui") ||
        exts["io.modelcontextprotocol/ui"].t() != crow::json::type::Object) {
        return false;
    }
    const auto& ui_ext = exts["io.modelcontextprotocol/ui"];
    if (!ui_ext.has("mimeTypes") || ui_ext["mimeTypes"].t() != crow::json::type::List) {
        return false;
    }
    for (const auto& mt : ui_ext["mimeTypes"]) {
        if (mt.t() == crow::json::type::String &&
            std::string(mt.s()) == "text/html;profile=mcp-app") {
            return true;
        }
    }
    return false;
}

bool MCPClientCapabilitiesDetector::supportsSampling(const MCPClientCapabilities& caps) {
    return caps.supports_sampling;
}

bool MCPClientCapabilitiesDetector::supportsRoots(const MCPClientCapabilities& caps) {
    return caps.supports_roots;
}

bool MCPClientCapabilitiesDetector::supportsLogging(const MCPClientCapabilities& caps) {
    return caps.supports_logging;
}

bool MCPClientCapabilitiesDetector::supportsMcpApp(const MCPClientCapabilities& caps) {
    return caps.supports_mcp_app;
}

std::vector<std::string> MCPClientCapabilitiesDetector::getSupportedProtocols(const MCPClientCapabilities& caps) {
    return caps.supported_protocols;
}

std::vector<std::string> MCPClientCapabilitiesDetector::extractSupportedProtocols(const crow::json::wvalue& capabilities) {
    std::vector<std::string> protocols;

    if (capabilities.t() != crow::json::type::Object) {
        return protocols;
    }

    // Look for protocols in various capability objects
    for (const auto& key : capabilities.keys()) {
        auto cap_value = capabilities[key];

        if (cap_value.t() == crow::json::type::Object) {
            // Check if this capability object has supported protocols
            if (cap_value.count("supportedProtocols") > 0) {
                auto protocols_value = cap_value["supportedProtocols"];

                if (protocols_value.t() == crow::json::type::List) {
                    for (size_t i = 0; i < protocols_value.size(); ++i) {
                        auto protocol = protocols_value[i];
                        if (protocol.t() == crow::json::type::String) {
                            protocols.push_back(protocol.dump());
                        }
                    }
                }
            }
        }
    }

    return protocols;
}

bool MCPClientCapabilitiesDetector::extractBooleanCapability(const crow::json::wvalue& capabilities,
                                                            const std::string& capability_name) {
    if (capabilities.count(capability_name) == 0) {
        return false;
    }

    auto cap_value = capabilities[capability_name];
    return cap_value.t() == crow::json::type::True;
}

} // namespace flapi
