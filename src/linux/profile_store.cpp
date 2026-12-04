#include "dyslexia_reader/linux/profile_store.hpp"

#include "dyslexia_reader/domain.hpp"

#include <cstdlib>
#include <filesystem>
#include <utility>

namespace dyslexia_reader::linux_platform {
namespace {

std::optional<std::string> system_environment(std::string_view name) {
    const std::string key(name);
    const char* value = std::getenv(key.c_str());
    if (value == nullptr || value[0] == '\0') {
        return std::nullopt;
    }
    return std::string(value);
}

XdgEnvironmentLookup use_system_environment(XdgEnvironmentLookup environment) {
    if (environment) {
        return environment;
    }
    return system_environment;
}

std::filesystem::path config_directory(
    const XdgEnvironmentLookup& environment) {
    const auto xdg = environment("XDG_CONFIG_HOME");
    if (xdg && std::filesystem::path(*xdg).is_absolute()) {
        return std::filesystem::path(*xdg) / "dyslexia-reader";
    }
    const auto home = environment("HOME");
    if (!home || !std::filesystem::path(*home).is_absolute()) {
        throw ReaderError(
            ReaderErrorCode::CacheFailed,
            "Neither absolute XDG_CONFIG_HOME nor HOME is available");
    }
    return std::filesystem::path(*home) / ".config" / "dyslexia-reader";
}

}  // namespace

XdgProfileStore::XdgProfileStore(XdgEnvironmentLookup environment)
    : store_(resolve_profile_path(use_system_environment(std::move(environment)))) {}

std::optional<ReadingProfile> XdgProfileStore::load() {
    return store_.load();
}

void XdgProfileStore::save(const ReadingProfile& profile) {
    store_.save(profile);
}

const std::filesystem::path& XdgProfileStore::profile_path() const noexcept {
    return store_.profile_path();
}

std::filesystem::path XdgProfileStore::resolve_profile_path(
    const XdgEnvironmentLookup& environment) {
    const auto lookup = use_system_environment(environment);
    return config_directory(lookup) / "reading-profile.json";
}

XdgSettingsStore::XdgSettingsStore(XdgEnvironmentLookup environment)
    : store_(resolve_settings_path(use_system_environment(std::move(environment)))) {}

std::optional<ApplicationSettings> XdgSettingsStore::load() const {
    return store_.load();
}

void XdgSettingsStore::save(const ApplicationSettings& settings) const {
    store_.save(settings);
}

const std::filesystem::path& XdgSettingsStore::settings_path() const noexcept {
    return store_.settings_path();
}

std::filesystem::path XdgSettingsStore::resolve_settings_path(
    const XdgEnvironmentLookup& environment) {
    const auto lookup = use_system_environment(environment);
    return config_directory(lookup) / "settings.json";
}

}  // namespace dyslexia_reader::linux_platform
