#include "dyslexia_reader/common/profile_store.hpp"

#include "json_file.hpp"

#include <nlohmann/json.hpp>

#include <cmath>
#include <cstdlib>
#include <limits>
#include <string>

namespace dyslexia_reader::common {
namespace {

using Json = nlohmann::json;

[[noreturn]] void invalid_profile(const std::string& message) {
    throw ReaderError(ReaderErrorCode::InvalidProfile, message);
}

void require_keys(const Json& object,
                  std::initializer_list<const char*> expected,
                  const char* objectName) {
    if (!object.is_object() || object.size() != expected.size()) {
        invalid_profile(std::string(objectName) +
                        " must contain exactly the schema-v1 fields");
    }
    for (const char* key : expected) {
        if (!object.contains(key)) {
            invalid_profile(std::string(objectName) +
                            " is missing field " + key);
        }
    }
}

float number_field(const Json& object, const char* key) {
    const auto& value = object.at(key);
    if (!value.is_number()) {
        invalid_profile(std::string(key) + " must be numeric");
    }
    const double number = value.get<double>();
    if (!std::isfinite(number) ||
        number < -std::numeric_limits<float>::max() ||
        number > std::numeric_limits<float>::max()) {
        invalid_profile(std::string(key) + " must be finite");
    }
    return static_cast<float>(number);
}

std::uint32_t integer_field(const Json& object, const char* key) {
    const auto& value = object.at(key);
    if (!value.is_number_unsigned() && !value.is_number_integer()) {
        invalid_profile(std::string(key) + " must be an integer");
    }
    const std::uint64_t number =
        value.is_number_unsigned()
            ? value.get<std::uint64_t>()
            : (value.get<std::int64_t>() < 0
                   ? std::numeric_limits<std::uint64_t>::max()
                   : static_cast<std::uint64_t>(value.get<std::int64_t>()));
    if (number > std::numeric_limits<std::uint32_t>::max()) {
        invalid_profile(std::string(key) + " is outside the supported range");
    }
    return static_cast<std::uint32_t>(number);
}

Json serialize(const ReadingProfile& profile) {
    if (profile.schemaVersion != 1 || !std::isfinite(profile.fontSizePt) ||
        profile.fontSizePt < 14.0F || profile.fontSizePt > 48.0F ||
        !std::isfinite(profile.letterSpacingEm) ||
        profile.letterSpacingEm < 0.0F || profile.letterSpacingEm > 0.2F ||
        !std::isfinite(profile.wordSpacingEm) ||
        profile.wordSpacingEm < 0.0F || profile.wordSpacingEm > 0.5F ||
        !std::isfinite(profile.lineHeight) || profile.lineHeight < 1.0F ||
        profile.lineHeight > 2.5F || profile.lineWidthCh < 35 ||
        profile.lineWidthCh > 100) {
        invalid_profile("Reading profile is outside schema-v1 bounds");
    }

    const char* family = nullptr;
    switch (profile.fontFamily) {
    case FontFamily::Lexend:
        family = "Lexend";
        break;
    case FontFamily::AtkinsonHyperlegible:
        family = "Atkinson Hyperlegible";
        break;
    case FontFamily::OpenDyslexic:
        family = "OpenDyslexic";
        break;
    default:
        invalid_profile("Unsupported font family");
    }
    const char* theme = nullptr;
    switch (profile.theme) {
    case ThemeId::WarmCream:
        theme = "warm-cream";
        break;
    case ThemeId::Sepia:
        theme = "sepia";
        break;
    case ThemeId::DarkHighContrast:
        theme = "dark-high-contrast";
        break;
    default:
        invalid_profile("Unsupported reading theme");
    }

    return {{"schemaVersion", profile.schemaVersion},
            {"fontFamily", family},
            {"fontSizePt", profile.fontSizePt},
            {"letterSpacingEm", profile.letterSpacingEm},
            {"wordSpacingEm", profile.wordSpacingEm},
            {"lineHeight", profile.lineHeight},
            {"lineWidthCh", profile.lineWidthCh},
            {"theme", theme},
            {"aids",
             {{"bionicReading", profile.aids.bionicReading},
              {"readingRuler", profile.aids.readingRuler},
              {"bimodalHighlighting", profile.aids.bimodalHighlighting}}}};
}

ReadingProfile parse(const Json& root) {
    require_keys(root,
                 {"schemaVersion", "fontFamily", "fontSizePt",
                  "letterSpacingEm", "wordSpacingEm", "lineHeight",
                  "lineWidthCh", "theme", "aids"},
                 "Reading profile");
    if (integer_field(root, "schemaVersion") != 1) {
        invalid_profile("Unsupported reading profile schemaVersion");
    }
    const auto& familyValue = root.at("fontFamily");
    const auto& themeValue = root.at("theme");
    if (!familyValue.is_string() || !themeValue.is_string()) {
        invalid_profile("fontFamily and theme must be strings");
    }

    ReadingProfile profile;
    const auto family = familyValue.get<std::string>();
    if (family == "Lexend") {
        profile.fontFamily = FontFamily::Lexend;
    } else if (family == "Atkinson Hyperlegible") {
        profile.fontFamily = FontFamily::AtkinsonHyperlegible;
    } else if (family == "OpenDyslexic") {
        profile.fontFamily = FontFamily::OpenDyslexic;
    } else {
        invalid_profile("Unsupported fontFamily");
    }
    const auto theme = themeValue.get<std::string>();
    if (theme == "warm-cream") {
        profile.theme = ThemeId::WarmCream;
    } else if (theme == "sepia") {
        profile.theme = ThemeId::Sepia;
    } else if (theme == "dark-high-contrast") {
        profile.theme = ThemeId::DarkHighContrast;
    } else {
        invalid_profile("Unsupported theme");
    }
    profile.schemaVersion = 1;
    profile.fontSizePt = number_field(root, "fontSizePt");
    profile.letterSpacingEm = number_field(root, "letterSpacingEm");
    profile.wordSpacingEm = number_field(root, "wordSpacingEm");
    profile.lineHeight = number_field(root, "lineHeight");
    profile.lineWidthCh = integer_field(root, "lineWidthCh");
    const auto& aids = root.at("aids");
    require_keys(aids, {"bionicReading", "readingRuler",
                        "bimodalHighlighting"},
                 "aids");
    for (const char* key : {"bionicReading", "readingRuler",
                            "bimodalHighlighting"}) {
        if (!aids.at(key).is_boolean()) {
            invalid_profile(std::string("aids.") + key + " must be boolean");
        }
    }
    profile.aids.bionicReading = aids.at("bionicReading").get<bool>();
    profile.aids.readingRuler = aids.at("readingRuler").get<bool>();
    profile.aids.bimodalHighlighting =
        aids.at("bimodalHighlighting").get<bool>();

    (void)serialize(profile);
    return profile;
}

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

}  // namespace

JsonReadingProfileStore::JsonReadingProfileStore()
    : profilePath_(default_profile_path()) {}

JsonReadingProfileStore::JsonReadingProfileStore(
    std::filesystem::path profilePath)
    : profilePath_(std::move(profilePath)) {}

std::optional<ReadingProfile> JsonReadingProfileStore::load() {
    std::error_code error;
    const bool exists = std::filesystem::exists(profilePath_, error);
    if (error) {
        throw ReaderError(ReaderErrorCode::CacheFailed,
                          "Could not inspect reading profile: " +
                              error.message());
    }
    if (!exists) {
        return std::nullopt;
    }
    try {
        const auto json = nlohmann::json::parse(
            detail::read_json_file(profilePath_));
        return parse(json);
    } catch (const ReaderError&) {
        throw;
    } catch (const nlohmann::json::exception& exception) {
        throw ReaderError(ReaderErrorCode::InvalidProfile,
                          std::string("Invalid reading profile JSON: ") +
                              exception.what());
    }
}

void JsonReadingProfileStore::save(const ReadingProfile& profile) {
    detail::write_json_file_atomic(profilePath_, serialize(profile).dump(2) + "\n");
}

std::filesystem::path JsonReadingProfileStore::default_profile_path() {
    return config_directory() / "reading-profile.json";
}

}  // namespace dyslexia_reader::common
