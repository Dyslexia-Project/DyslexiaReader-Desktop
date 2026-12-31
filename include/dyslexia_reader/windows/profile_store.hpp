#pragma once

#include "dyslexia_reader/interfaces.hpp"

#include <filesystem>
#include <optional>

namespace dyslexia_reader::windows {

struct DesktopUiState {
    ReaderMode mode = ReaderMode::Floating;
    DesktopLayoutVariant layoutVariant = DesktopLayoutVariant::StandaloneWindow;
    ReaderLanguage language = ReaderLanguage::English;
    bool compactToolbar = true;
    bool quickAccessPill = true;
    // Opt-in: companion auto-tiling must not silently reflow a user's source
    // window on every layout switch. Off by default; toggled via tray/button.
    bool autoTileSidecar = false;
    // Sidecar dock edge (false = right, the default). For dual-monitor setups.
    bool sidecarDockLeft = false;
    bool cloudConsentAccepted = false;
    bool appendNextSnip = false;
    std::string profileEtag;
    bool profileSyncDirty = false;
    bool usabilityStudyOptIn = false;
};

class JsonReadingProfileStore final : public IReadingProfileStore {
public:
    JsonReadingProfileStore();
    explicit JsonReadingProfileStore(std::filesystem::path profilePath);

    std::optional<ReadingProfile> load() override;
    void save(const ReadingProfile& profile) override;

    ReaderMode load_reader_mode() const;
    void save_reader_mode(ReaderMode mode) const;

    DesktopUiState load_ui_state() const;
    void save_ui_state(const DesktopUiState& state) const;

    const std::filesystem::path& profile_path() const noexcept {
        return profilePath_;
    }

    static std::filesystem::path default_profile_path();

private:
    std::filesystem::path ui_state_path() const;

    std::filesystem::path profilePath_;
};

}  // namespace dyslexia_reader::windows
