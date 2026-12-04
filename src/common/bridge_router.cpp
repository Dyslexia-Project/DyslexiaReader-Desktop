#include "dyslexia_reader/common/bridge_router.hpp"

#include <stdexcept>
#include <utility>

namespace dyslexia_reader::common {

void BridgeRouter::register_command(std::string name, Handler handler) {
    if (name.empty() || name.size() > 64 || !handler) {
        throw std::invalid_argument("Bridge command requires a name and handler");
    }
    for (const unsigned char ch : name) {
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
              (ch >= '0' && ch <= '9') || ch == '_' || ch == '-')) {
            throw std::invalid_argument("Bridge command name is not an identifier");
        }
    }
    if (!handlers_.emplace(std::move(name), std::move(handler)).second) {
        throw std::invalid_argument("Bridge command is already registered");
    }
}

std::string BridgeRouter::dispatch(const std::string& requestJson) const {
    try {
        if (requestJson.size() > 1024U * 1024U) {
            return nlohmann::json{{"ok", false},
                                  {"error", "Bridge request exceeds 1 MiB"}}
                .dump();
        }
        const auto request = nlohmann::json::parse(requestJson);
        if (!request.is_object() || request.size() != 2 ||
            !request.contains("command") || !request.contains("payload") ||
            !request.at("command").is_string() ||
            !request.at("payload").is_object()) {
            return nlohmann::json{{"ok", false},
                                  {"error", "Invalid bridge request"}}.dump();
        }
        const std::string command = request.at("command").get<std::string>();
        const auto found = handlers_.find(command);
        if (found == handlers_.end()) {
            return nlohmann::json{{"ok", false},
                                  {"error", "Unknown bridge command"}}.dump();
        }
        return nlohmann::json{{"ok", true},
                              {"result", found->second(request.at("payload"))}}
            .dump();
    } catch (const std::exception& exception) {
        return nlohmann::json{{"ok", false},
                              {"error", exception.what()}}.dump();
    }
}

}  // namespace dyslexia_reader::common
