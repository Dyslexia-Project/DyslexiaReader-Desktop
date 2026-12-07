#pragma once

#include "dyslexia_reader/interfaces.hpp"

#include <filesystem>
#include <optional>
#include <string>

namespace dyslexia_reader::common {

class JsonSettingsStore final : public ISettingsStore {
public:
    explicit JsonSettingsStore(std::filesystem::path settingsPath);

    std::optional<ApplicationSettings> load() const override;
    void save(const ApplicationSettings& settings) const override;
    const std::filesystem::path& settings_path() const noexcept {
        return settingsPath_;
    }

    static std::filesystem::path default_settings_path();

private:
    std::filesystem::path settingsPath_;
};

}  // namespace dyslexia_reader::common
