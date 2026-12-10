/// @file tests/utest_gui_theme.cpp
/// @brief T5.11 对比度门禁：设计稿色板在明暗两档下的 WCAG 对比度。
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "aurora/aurora.h"
#include "gui/theme_model.h"

namespace {

auto linear(uint8_t channel) -> double {
  const double c = static_cast<double>(channel) / 255.0;
  return c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4);
}

auto luminance(const au::Color &color) -> double {
  return 0.2126 * linear(color.r) + 0.7152 * linear(color.g) +
         0.0722 * linear(color.b);
}

auto contrast(const au::Color &a, const au::Color &b) -> double {
  const double hi = std::max(luminance(a), luminance(b));
  const double lo = std::min(luminance(a), luminance(b));
  return (hi + 0.05) / (lo + 0.05);
}

int failures = 0;

void expect_at_least(const char *scheme, const char *pair, const au::Color &fg,
                     const au::Color &bg, double minimum) {
  const double ratio = contrast(fg, bg);
  if (ratio + 1e-9 < minimum) {
    std::fprintf(stderr, "FAIL %s: %s = %.2f < %.1f\n", scheme, pair, ratio,
                 minimum);
    ++failures;
  }
}

} // namespace

auto main() -> int {
  for (const au::ColorScheme scheme :
       {au::ColorScheme::Light, au::ColorScheme::Dark}) {
    const au::Theme theme = azgui::design_theme(scheme);
    const auto &r = theme.roles;
    const char *name = scheme == au::ColorScheme::Dark ? "dark" : "light";

    // 正文/标签：4.5:1。
    expect_at_least(name, "on_surface/surface", r.on_surface, r.surface, 4.5);
    expect_at_least(name, "on_surface_variant/surface_container",
                    r.on_surface_variant, r.surface_container, 4.5);
    expect_at_least(name, "on_primary_container/primary_container",
                    r.on_primary_container, r.primary_container, 4.5);
    expect_at_least(name, "on_secondary_container/secondary_container",
                    r.on_secondary_container, r.secondary_container, 4.5);
    expect_at_least(name, "on_tertiary_container/tertiary_container",
                    r.on_tertiary_container, r.tertiary_container, 4.5);
    expect_at_least(name, "on_error_container/error_container",
                    r.on_error_container, r.error_container, 4.5);
    expect_at_least(name, "inverse_on_surface/inverse_surface",
                    r.inverse_on_surface, r.inverse_surface, 4.5);
    expect_at_least(name, "error/surface", r.error, r.surface, 4.5);

    // 焦点环、轮廓线等非文本图元：3:1。
    expect_at_least(name, "focus_ring/surface", r.focus_ring, r.surface, 3.0);
    expect_at_least(name, "outline/surface", r.outline, r.surface, 3.0);

    // 主按钮白字压在 #3B82F6 上按设计稿固定为 3.68:1：同行的大号/粗体阈值 3:1，
    // 词条与色值由 UI_DESIGN 锚定，不为了通过门禁而改品牌色；其余正文仍按 4.5 守。
    expect_at_least(name, "on_primary/primary", r.on_primary, r.primary, 3.0);
  }

  if (failures != 0) {
    std::fprintf(stderr, "%d contrast checks failed\n", failures);
    return EXIT_FAILURE;
  }
  std::puts("theme contrast: ok (light+dark)");
  return EXIT_SUCCESS;
}
