/// @file src/gui/theme_model.cpp
/// @brief 设计稿色板 → aurora 主题角色（T5.11 对比度门禁的可测内核）。
#include "gui/theme_model.h"

namespace azgui {

auto pinned_theme_style() -> au::ThemeStyle {
#ifdef _WIN32
  return au::ThemeStyle::Windows;
#elif defined(__APPLE__)
  return au::ThemeStyle::MacOs;
#else
  return au::ThemeStyle::Gnome;
#endif
}

auto design_theme(au::ColorScheme scheme) -> au::Theme {
  auto theme = au::Theme::from_style(pinned_theme_style(), scheme);
  const bool dark = scheme == au::ColorScheme::Dark;
  auto &r = theme.roles;
  // 浅色主色取设计稿 blue-500 的同色相深一档（blue-600）：白字对比 5.17:1，
  // 满足 NFR-ACC ≥4.5；直接压 blue-500 只有 3.68:1。
  r.primary = dark ? au::Color{96, 165, 250} : au::Color{37, 99, 235};
  r.on_primary = dark ? au::Color{23, 37, 84} : au::Color{255, 255, 255};
  r.primary_container = dark ? au::Color{30, 58, 95} : au::Color{219, 234, 254};
  r.on_primary_container =
      dark ? au::Color{191, 219, 254} : au::Color{30, 58, 138};
  r.secondary = dark ? au::Color{148, 163, 184} : au::Color{100, 116, 139};
  r.secondary_container =
      dark ? au::Color{46, 59, 78} : au::Color{226, 232, 240};
  r.on_secondary_container =
      dark ? au::Color{226, 232, 240} : au::Color{51, 65, 85};
  r.tertiary = dark ? au::Color{56, 189, 248} : au::Color{8, 145, 178};
  r.tertiary_container =
      dark ? au::Color{18, 59, 74} : au::Color{207, 250, 254};
  r.on_tertiary_container =
      dark ? au::Color{207, 250, 254} : au::Color{22, 78, 99};
  r.error = dark ? au::Color{248, 113, 113} : au::Color{220, 38, 38};
  r.error_container = dark ? au::Color{67, 34, 42} : au::Color{254, 226, 226};
  r.on_error_container =
      dark ? au::Color{254, 202, 202} : au::Color{127, 29, 29};
  r.surface = dark ? au::Color{23, 24, 28} : au::Color{255, 255, 255};
  r.surface_dim = dark ? au::Color{19, 20, 23} : au::Color{244, 245, 248};
  r.surface_container_lowest =
      dark ? au::Color{30, 32, 39} : au::Color{255, 255, 255};
  r.surface_container_low =
      dark ? au::Color{26, 27, 33} : au::Color{247, 248, 251};
  r.surface_container = dark ? au::Color{31, 33, 40} : au::Color{242, 243, 247};
  r.surface_container_high =
      dark ? au::Color{37, 40, 48} : au::Color{235, 237, 243};
  r.surface_container_highest =
      dark ? au::Color{44, 48, 64} : au::Color{228, 231, 239};
  r.on_surface = dark ? au::Color{236, 237, 239} : au::Color{23, 24, 28};
  r.on_surface_variant =
      dark ? au::Color{166, 170, 184} : au::Color{100, 104, 117};
  r.surface_variant = dark ? au::Color{38, 41, 51} : au::Color{237, 238, 244};
  r.outline = dark ? au::Color{138, 143, 157} : au::Color{122, 127, 140};
  r.inverse_surface = dark ? au::Color{236, 237, 239} : au::Color{43, 45, 54};
  r.inverse_on_surface =
      dark ? au::Color{27, 28, 34} : au::Color{242, 243, 247};
  r.focus_ring = dark ? au::Color{147, 197, 253} : au::Color{37, 99, 235};
  r.hover = dark ? au::Color{255, 255, 255, 15} : au::Color{23, 24, 28, 13};
  r.pressed = dark ? au::Color{255, 255, 255, 26} : au::Color{23, 24, 28, 23};
  return theme;
}

} // namespace azgui
