#include "dyslexia_reader/common/settings_store.hpp"

#include "json_file.hpp"

#include <nlohmann/json.hpp>

#include <cstdlib>
#include <limits>
#include <string>

namespace dyslexia_reader::common {
namespace {

using Json = nlohmann::json;

std::filesystem::path config_directory() {
    const char* xdg = std::getenv("XDG_CONFIG_HOME");
    if (xdg != nullptr && xdg[0] == '/') {
        return std::filesystem::path(xdg) / "DyslexiaReader";
    }
    const char* home = std::getenv("HOME");
    if (home == nullptr || home[0] != '/') {
        throw ReaderError(ReaderErrorCode::CacheFailed,
                          "Neither absolute XDG_CONFIG_HOME nor HOME is set");
    }
    return std::filesystem::path(home) / ".config" / "DyslexiaReader";
}

std::uint32_t read_uint(const Json& object, const char* key) {
    const auto& value = object.at(key);
    if (!value.is_number_integer() && !value.is_number_unsigned()) {
        throw ReaderError(ReaderErrorCode::InvalidProfile,
                          std::string(key) + " must be an integer");
    }
    const std::uint64_t number =
        value.is_number_unsigned()
            ? value.get<std::uint64_t>()
            : (value.get<std::int64_t>() < 0
                   ? std::numeric_limits<std::uint64_t>::max()
                   : static_cast<std::uint64_t>(value.get<std::int64_t>()));
    if (number > std::numeric_limits<std::uint32_t>::max()) {
        throw ReaderError(ReaderErrorCode::InvalidProfile,
                          std::string(key) + " is out of range");
    }
    return static_cast<std::uint32_t>(number);
}

}  // namespace

JsonSettingsStore::JsonSettingsStore(std::filesystem::path settingsPath)
    : settingsPath_(std::move(settingsPath)) {}

std::optional<ApplicationSettings> JsonSettingsStore::load() const {
    std::error_code error;
    const bool exists = std::filesystem::exists(settingsPath_, error);
    if (error) {
        throw ReaderError(ReaderErrorCode::CacheFailed,
                          "Could not inspect application settings: " +
                              error.message());
    }
    if (!exists) {
        return std::nullopt;
    }
    try {
        const Json root = Json::parse(detail::read_json_file(settingsPath_));
        if (!root.is_object() || root.size() != 5 ||
            !root.contains("schemaVersion") || !root.contains("mode") ||
            !root.contains("windowWidth") || !root.contains("windowHeight") ||
            !root.contains("preferredVoiceId")) {
            throw ReaderError(ReaderErrorCode::InvalidProfile,
                              "Settings must match the exact schema-v1 shape");
        }
        ApplicationSettings settings;
        settings.schemaVersion = read_uint(root, "schemaVersion");
        if (settings.schemaVersion != 1 ||
            !root.at("mode").is_string() ||
            !root.at("preferredVoiceId").is_string()) {
            throw ReaderError(ReaderErrorCode::InvalidProfile,
                              "Invalid application settings field types");
        }
        const auto mode = root.at("mode").get<std::string>();
        if (mode == "floating") {
            settings.mode = ReaderMode::Floating;
        } else if (mode == "focus") {
            settings.mode = ReaderMode::Focus;
        } else {
            throw ReaderError(ReaderErrorCode::InvalidProfile,
                              "Unsupported reader mode in settings");
        }
        settings.windowWidth = read_uint(root, "windowWidth");
        settings.windowHeight = read_uint(root, "windowHeight");
        if (settings.windowWidth < 640 || settings.windowWidth > 8192 ||
            settings.windowHeight < 360 || settings.windowHeight > 8192) {
            throw ReaderError(ReaderErrorCode::InvalidProfile,
                              "Saved window size is outside supported bounds");
        }
        settings.preferredVoiceId =
            root.at("preferredVoiceId").get<std::string>();
        if (settings.preferredVoiceId.size() > 512) {
            throw ReaderError(ReaderErrorCode::InvalidProfile,
                              "preferredVoiceId exceeds 512 bytes");
        }
        return settings;
    } catch (const ReaderError&) {
        throw;
    } catch (const Json::exception& exception) {
        throw ReaderError(ReaderErrorCode::InvalidProfile,
                          std::string("Invalid settings JSON: ") +
                              exception.what());
    }
}

void JsonSettingsStore::save(const ApplicationSettings& settings) const {
    if (settings.schemaVersion != 1 || settings.windowWidth < 640 ||
        settings.windowWidth > 8192 || settings.windowHeight < 360 ||
        settings.windowHeight > 8192 ||
        settings.preferredVoiceId.size() > 512) {
        throw ReaderError(ReaderErrorCode::InvalidProfile,
                          "Application settings are outside schema-v1 bounds");
    }
    const char* mode = nullptr;
    switch (settings.mode) {
    case ReaderMode::Floating:
        mode = "floating";
        break;
    case ReaderMode::Focus:
        mode = "focus";
        break;
    default:
        throw ReaderError(ReaderErrorCode::InvalidProfile,
                          "Unsupported reader mode");
    }
    const Json payload{{"schemaVersion", settings.schemaVersion},
                       {"mode", mode},
                       {"windowWidth", settings.windowWidth},
                       {"windowHeight", settings.windowHeight},
                       {"preferredVoiceId", settings.preferredVoiceId}};
    detail::write_json_file_atomic(settingsPath_, payload.dump(2) + "\n");
}

std::filesystem::path JsonSettingsStore::default_settings_path() {
    return config_directory() / "settings.json";
}

}  // namespace dyslexia_reader::common
