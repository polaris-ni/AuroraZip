/// @file tests/utest_gui_preview.cpp
/// @brief 预览类型判定与文本裁剪单测（T5.12，FR-GUI-06）。
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "gui/preview_model.h"

#define CHECK(condition)                                                                \
  do {                                                                                  \
    if (!(condition)) {                                                                 \
      std::fprintf(stderr, "CHECK failed: %s (%s:%d)\n", #condition, __FILE__, __LINE__); \
      std::exit(1);                                                                     \
    }                                                                                   \
  } while (false)

namespace {

using azgui::PreviewKind;

void classify_by_extension() {
  CHECK(azgui::preview_kind_for("a/b/photo.PNG") == PreviewKind::Image);
  CHECK(azgui::preview_kind_for("readme.md") == PreviewKind::Text);
  CHECK(azgui::preview_kind_for("dir/") == PreviewKind::None);
  CHECK(azgui::preview_kind_for("archive.zip") == PreviewKind::None);
  CHECK(azgui::preview_kind_for("noext") == PreviewKind::None);
  CHECK(azgui::preview_kind_for("a.b/c") == PreviewKind::None);
}

void text_normalises_and_truncates() {
  const std::vector<std::uint8_t> raw{'a', '\r', '\n', 'b', '\0', 'c',
                                      '\x01', '\n', 'd'};
  CHECK(azgui::preview_text_from_bytes(raw) == "a\nbc\nd");

  std::vector<std::uint8_t> many;
  for (int i = 0; i < 10; ++i) {
    many.push_back('x');
    many.push_back('\n');
  }
  const auto capped = azgui::preview_text_from_bytes(many, 100, 4);
  CHECK(std::ranges::count(capped, '\n') == 3);
}

void utf8_is_validated_without_splitting() {
  const std::vector<std::uint8_t> raw{static_cast<std::uint8_t>(0xE4),
                                      static_cast<std::uint8_t>(0xB8),
                                      static_cast<std::uint8_t>(0xAD),
                                      static_cast<std::uint8_t>(0xFF)};
  CHECK(azgui::preview_text_from_bytes(raw) == "\xE4\xB8\xAD?");

  const std::vector<std::uint8_t> clipped{static_cast<std::uint8_t>(0xE4),
                                          static_cast<std::uint8_t>(0xB8),
                                          static_cast<std::uint8_t>(0xAD)};
  CHECK(azgui::preview_text_from_bytes(clipped, 2).empty());

  const std::vector<std::uint8_t> overlong{static_cast<std::uint8_t>(0xC0),
                                           static_cast<std::uint8_t>(0x80)};
  CHECK(azgui::preview_text_from_bytes(overlong) == "??");
}

}  // namespace

auto main() -> int {
  classify_by_extension();
  text_normalises_and_truncates();
  utf8_is_validated_without_splitting();
  return 0;
}
