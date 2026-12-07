#pragma once

#include "dyslexia_reader/common/profile_store.hpp"
#include "dyslexia_reader/common/settings_store.hpp"

#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace dyslexia_reader::linux_platform {

using XdgEnvironmentLookup =
    std::function<std::optional<std::string>(std::string_view)>;

class XdgProfileStore final : public IReadingProfileStore {
public:
    explicit XdgProfileStore(XdgEnvironmentLookup environment = {});

    std::optional<ReadingProfile> load() override;
    void save(const ReadingProfile& profile) override;
    const std::filesystem::path& profile_path() const noexcept;

    static std::filesystem::path resolve_profile_path(
        const XdgEnvironmentLookup& environment);

private:
    common::JsonReadingProfileStore store_;
};

class XdgSettingsStore final : public ISettingsStore {
public:
    explicit XdgSettingsStore(XdgEnvironmentLookup environment = {});

    std::optional<ApplicationSettings> load() const override;
    void save(const ApplicationSettings& settings) const override;
    const std::filesystem::path& settings_path() const noexcept;

    static std::filesystem::path resolve_settings_path(
        const XdgEnvironmentLookup& environment);

private:
    common::JsonSettingsStore store_;
};

}  // namespace dyslexia_reader::linux_platform
