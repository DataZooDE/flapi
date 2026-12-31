#pragma once

#include <crow.h>
#include "crow/middlewares/cors.h"
#include <algorithm>
#include <yaml-cpp/yaml.h>
#include <memory>

#include "config_manager.hpp"
#include "cors_middleware.hpp"
#include "database_manager.hpp"
#include "auth_middleware.hpp"
#include "rate_limit_middleware.hpp"
#include "flapi_app.hpp"

namespace flapi {

class OpenAPIDocGenerator {
public:
    OpenAPIDocGenerator(std::shared_ptr<ConfigManager> cm, std::shared_ptr<DatabaseManager> dm);
    YAML::Node generateDoc(flapi::FlapiApp& app, bool describe_sql = true);
    YAML::Node generateConfigServiceDoc(flapi::FlapiApp& app);

private:
    std::shared_ptr<ConfigManager> configManager;
    std::shared_ptr<DatabaseManager> dbManager;
    
    YAML::Node generateOperation(const EndpointConfig& endpoint, const std::string& method, bool describe_sql = true);
    YAML::Node generateParameters(const std::vector<RequestFieldConfig>& requestFields);
    // limit/offset (paginated reads) and format, unless the endpoint declares them.
    void addReadParameters(YAML::Node& parameters, const EndpointConfig& endpoint);
    void addSecurity(YAML::Node& operation, const std::string& auth_type);
    YAML::Node generateResponseSchema(const EndpointConfig& endpoint, bool describe_sql = true);
    
    // Config service specific documentation
    void addConfigServicePaths(YAML::Node& paths);
    YAML::Node createOperation(const std::string& summary, const std::string& description,
                               const std::string& tag = "");
    void addParameter(YAML::Node& parameters, const std::string& name, const std::string& in,
                     const std::string& type, bool required, const std::string& description);
    void addResponse(YAML::Node& responses, const std::string& code, const std::string& description,
                    const std::string& schema_ref = "");
    void addRequestBody(YAML::Node& operation, const std::string& description,
                       const std::string& schema_ref = "");
};

} // namespace flapi