#include "app/settings.hpp"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>

#include "app/paths.hpp"

namespace jtcli {

namespace {

namespace fs = std::filesystem;

fs::path settings_path() {
    return config_dir() / "settings.json";
}

// Extract the string value of a top-level JSON field. Tolerates whitespace
// and ignores everything outside the "key": "value" shape. Returns empty if
// not found. This is intentionally minimal — settings.json only ever holds a
// flat object with two known string fields.
std::string find_field(std::string_view text, std::string_view key) {
    std::string needle;
    needle.reserve(key.size() + 2);
    needle.push_back('"');
    needle.append(key);
    needle.push_back('"');

    auto pos = text.find(needle);
    if (pos == std::string_view::npos) {
        return {};
    }
    pos = text.find(':', pos + needle.size());
    if (pos == std::string_view::npos) {
        return {};
    }
    pos = text.find('"', pos + 1);
    if (pos == std::string_view::npos) {
        return {};
    }
    const auto end = text.find('"', pos + 1);
    if (end == std::string_view::npos) {
        return {};
    }
    return std::string{text.substr(pos + 1, end - pos - 1)};
}

}  // namespace

Settings load_settings() {
    Settings out{};

    std::ifstream in(settings_path(), std::ios::binary);
    if (!in.is_open()) {
        return out;
    }
    std::ostringstream buf;
    buf << in.rdbuf();
    const std::string text = buf.str();

    const std::string theme = find_field(text, "theme");
    if (theme == "light") {
        out.theme = jtui::theme::ThemeMode::Light;
    } else if (theme == "dark") {
        out.theme = jtui::theme::ThemeMode::Dark;
    }

    const std::string locale = find_field(text, "locale");
    if (locale == "en") {
        out.locale = Locale::EnUS;
    } else if (locale == "zh") {
        out.locale = Locale::ZhCN;
    }

    const std::string open_mode = find_field(text, "default_open_mode");
    if (open_mode == "editor") {
        out.default_open_mode = DefaultOpenMode::Editor;
    } else if (open_mode == "system") {
        out.default_open_mode = DefaultOpenMode::System;
    }

    const std::string auto_upload = find_field(text, "auto_upload_after_save");
    if (auto_upload == "false") {
        out.auto_upload_after_save = false;
    } else if (auto_upload == "true") {
        out.auto_upload_after_save = true;
    }

    return out;
}

void save_settings(const Settings& s) {
    std::error_code ec;
    fs::create_directories(config_dir(), ec);
    // Best-effort: if the directory can't be created we still try to write,
    // and the ofstream failure below silently swallows it. Settings are not
    // critical to the app running.

    std::ofstream out(settings_path(), std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        return;
    }

    const char* theme_str = (s.theme == jtui::theme::ThemeMode::Light) ? "light" : "dark";
    const char* locale_str = (s.locale == Locale::EnUS) ? "en" : "zh";
    const char* open_mode_str =
        (s.default_open_mode == DefaultOpenMode::Editor) ? "editor" : "system";
    const char* auto_upload_str = s.auto_upload_after_save ? "true" : "false";

    out << "{\n"
        << "  \"theme\": \"" << theme_str << "\",\n"
        << "  \"locale\": \"" << locale_str << "\",\n"
        << "  \"default_open_mode\": \"" << open_mode_str << "\",\n"
        << "  \"auto_upload_after_save\": \"" << auto_upload_str << "\"\n"
        << "}\n";
}

}  // namespace jtcli
