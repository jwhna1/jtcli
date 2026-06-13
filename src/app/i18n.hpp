#pragma once

#include <string>
#include <string_view>

#include "jtui/jtui.hpp"

namespace jtcli {

enum class Locale {
    ZhCN,
    EnUS,
};

class LocaleManager {
public:
    [[nodiscard]] static Locale current() noexcept;
    static void set(Locale locale);

    [[nodiscard]] static jtui::Signal<Locale>& on_changed() noexcept;

    LocaleManager() = delete;
};

[[nodiscard]] std::string tr(std::string_view key);

}  // namespace jtcli
