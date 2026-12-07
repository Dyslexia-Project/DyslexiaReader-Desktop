#pragma once

#include <nlohmann/json.hpp>

#include <functional>
#include <map>
#include <string>

namespace dyslexia_reader::common {

class BridgeRouter final {
public:
    using Handler = std::function<nlohmann::json(const nlohmann::json&)>;

    void register_command(std::string name, Handler handler);
    std::string dispatch(const std::string& requestJson) const;

private:
    std::map<std::string, Handler> handlers_;
};

}  // namespace dyslexia_reader::common
