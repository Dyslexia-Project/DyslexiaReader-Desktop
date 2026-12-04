#pragma once

#include "dyslexia_reader/interfaces.hpp"

#include <filesystem>

namespace dyslexia_reader::common {

class JsonReadingProfileStore final : public IReadingProfileStore {
public:
    JsonReadingProfileStore();
    explicit JsonReadingProfileStore(std::filesystem::path profilePath);

    std::optional<ReadingProfile> load() override;
    void save(const ReadingProfile& profile) override;

    const std::filesystem::path& profile_path() const noexcept {
        return profilePath_;
    }

    static std::filesystem::path default_profile_path();

private:
    std::filesystem::path profilePath_;
};

}  // namespace dyslexia_reader::common
