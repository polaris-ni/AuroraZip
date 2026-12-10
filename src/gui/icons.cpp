#include "gui/icons.h"

#include <array>
#include <string>
#include <utility>
#include <vector>

#include "aurora/icon/icon.h"

namespace au = aurora;

namespace azgui {
namespace {

/// @brief 把 body 片段包成 22×22、白色描边的 SVG 源。
/// @param body SVG 元素序列（只用 rect / line / polyline / polygon / circle / ellipse）。
/// @return 可直接交给 `IconData::svg` 的 UTF-8 字节。
[[nodiscard]] auto wrap(const char *body) -> std::vector<std::uint8_t> {
  // aurora-issue: AI-013 —— 内置 SVG 子集不支持 <path> / 分组样式继承 / 变换，因此：
  // ① 图标只能由 rect / line / polyline / polygon / circle / ellipse 拼出；
  // ② 样式不能写在 <g> 上，必须逐元素重复（下面的循环给每个元素补同一组属性）；
  // ③ 着色靠光栅期 tint（通道相乘），源色一律纯白。
  constexpr const char *kStyle =
      " fill=\"none\" stroke=\"#ffffff\" stroke-width=\"1.4\""
      " stroke-linecap=\"round\" stroke-linejoin=\"round\"";
  std::string svg;
  svg.reserve(512);
  svg.append("<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 22 22\" "
             "width=\"22\" height=\"22\">");
  std::string elements{body};
  for (const char *tag : {"rect", "circle", "ellipse", "line", "polygon", "polyline"}) {
    const std::string needle = std::string{"<"} + tag + " ";
    const std::string replacement = needle + kStyle + " ";
    std::size_t at = 0;
    while ((at = elements.find(needle, at)) != std::string::npos) {
      elements.replace(at, needle.size(), replacement);
      at += replacement.size();
    }
  }
  svg.append(elements);
  svg.append("</svg>");
  return std::vector<std::uint8_t>(svg.begin(), svg.end());
}

/// @brief 语义名 → SVG body 的表项。
struct Entry {
  const char *name;
  const char *body;
};

/// @brief 语义名表（名与 06-visual 的 icon registry 对齐）。
constexpr std::array<Entry, 24> kIcons{{
    {"app",
     "<rect x=\"3\" y=\"3\" width=\"16\" height=\"16\" rx=\"5\"/>"
     "<polyline points=\"7.5,15 11,7 14.5,15\"/><line x1=\"9\" y1=\"12.5\" x2=\"13\" y2=\"12.5\"/>"},
    {"archive",
     "<rect x=\"5\" y=\"2.5\" width=\"12\" height=\"17\" rx=\"2\"/>"
     "<line x1=\"8.5\" y1=\"6.5\" x2=\"13.5\" y2=\"6.5\"/>"
     "<line x1=\"8.5\" y1=\"9.5\" x2=\"13.5\" y2=\"9.5\"/>"
     "<line x1=\"8.5\" y1=\"12.5\" x2=\"13.5\" y2=\"12.5\"/>"},
    {"archive_add",
     "<rect x=\"5\" y=\"2.5\" width=\"12\" height=\"17\" rx=\"2\"/>"
     "<line x1=\"11\" y1=\"8.5\" x2=\"11\" y2=\"16\"/><line x1=\"7.5\" y1=\"12.2\" x2=\"14.5\" y2=\"12.2\"/>"},
    {"archive_extract",
     "<rect x=\"5\" y=\"2.5\" width=\"12\" height=\"17\" rx=\"2\"/>"
     "<line x1=\"11\" y1=\"9\" x2=\"11\" y2=\"16.5\"/>"
     "<polyline points=\"8,13.5 11,16.5 14,13.5\"/>"},
    {"archive_test",
     "<circle cx=\"11\" cy=\"11\" r=\"6\"/>"
     "<polyline points=\"7.8,11 10,13.2 14.2,8.6\"/>"},
    {"search",
     "<circle cx=\"10\" cy=\"10\" r=\"5.5\"/><line x1=\"14\" y1=\"14\" x2=\"18\" y2=\"18\"/>"},
    {"trash",
     "<line x1=\"5.5\" y1=\"6.5\" x2=\"16.5\" y2=\"6.5\"/>"
     "<polyline points=\"7.2,6.5 7.8,18.5 14.2,18.5 14.8,6.5\"/>"
     "<line x1=\"8.5\" y1=\"6.5\" x2=\"8.5\" y2=\"4\"/><line x1=\"8.5\" y1=\"4\" x2=\"13.5\" y2=\"4\"/>"
     "<line x1=\"13.5\" y1=\"4\" x2=\"13.5\" y2=\"6.5\"/>"},
    {"task_center",
     "<line x1=\"4.5\" y1=\"6\" x2=\"17.5\" y2=\"6\"/>"
     "<line x1=\"4.5\" y1=\"11\" x2=\"17.5\" y2=\"11\"/>"
     "<line x1=\"4.5\" y1=\"16\" x2=\"12.5\" y2=\"16\"/>"},
    {"settings",
     "<circle cx=\"11\" cy=\"11\" r=\"3.2\"/>"
     "<line x1=\"11\" y1=\"2.8\" x2=\"11\" y2=\"4.8\"/><line x1=\"11\" y1=\"17.2\" x2=\"11\" y2=\"19.2\"/>"
     "<line x1=\"2.8\" y1=\"11\" x2=\"4.8\" y2=\"11\"/><line x1=\"17.2\" y1=\"11\" x2=\"19.2\" y2=\"11\"/>"
     "<line x1=\"4.4\" y1=\"4.4\" x2=\"5.8\" y2=\"5.8\"/><line x1=\"16.2\" y1=\"16.2\" x2=\"17.6\" y2=\"17.6\"/>"
     "<line x1=\"4.4\" y1=\"17.6\" x2=\"5.8\" y2=\"16.2\"/><line x1=\"16.2\" y1=\"5.8\" x2=\"17.6\" y2=\"4.4\"/>"},
    {"chevron_right",
     "<polyline points=\"8.5,6 14,11 8.5,16\"/>"},
    {"chevron_down",
     "<polyline points=\"6,8.5 11,14 16,8.5\"/>"},
    {"chevron_up",
     "<polyline points=\"6,13.5 11,8 16,13.5\"/>"},
    {"folder",
     "<polygon points=\"3.5,6.5 8.8,6.5 10.8,9 18.5,9 18.5,17.5 3.5,17.5\"/>"},
    {"folder_open",
     "<polygon points=\"3.5,6.5 8.8,6.5 10.8,9 18.5,9 18.5,17.5 3.5,17.5\"/>"
     "<line x1=\"11\" y1=\"11.5\" x2=\"11\" y2=\"16\"/>"
     "<polyline points=\"9.2,14 11,16 12.8,14\"/>"},
    {"file",
     "<polygon points=\"6.5,2.5 12.5,2.5 17,7 17,19.5 6.5,19.5\"/>"
     "<line x1=\"12.5\" y1=\"2.5\" x2=\"12.5\" y2=\"7\"/><line x1=\"12.5\" y1=\"7\" x2=\"17\" y2=\"7\"/>"},
    {"lock",
     "<rect x=\"5.5\" y=\"10\" width=\"11\" height=\"9\" rx=\"2\"/>"
     "<polyline points=\"8.4,10 8.4,8 9.2,6.6 10.6,6 11.4,6 12.8,6.6 13.6,8 13.6,10\"/>"},
    {"image",
     "<rect x=\"3.5\" y=\"4.5\" width=\"15\" height=\"13\" rx=\"3\"/>"
     "<circle cx=\"8\" cy=\"9\" r=\"1.4\"/>"
     "<polyline points=\"4.5,16 9,11.5 12,14.5 15,11.8 18,15\"/>"},
    {"check",
     "<polyline points=\"5,11.5 9,15.5 17,6\"/>"},
    {"warning",
     "<polygon points=\"11,3.5 19.5,18.5 2.5,18.5\"/>"
     "<line x1=\"11\" y1=\"9\" x2=\"11\" y2=\"13.6\"/><line x1=\"11\" y1=\"16.2\" x2=\"11\" y2=\"16.9\"/>"},
    {"error",
     "<circle cx=\"11\" cy=\"11\" r=\"7.5\"/>"
     "<line x1=\"8.5\" y1=\"8.5\" x2=\"13.5\" y2=\"13.5\"/><line x1=\"13.5\" y1=\"8.5\" x2=\"8.5\" y2=\"13.5\"/>"},
    {"info",
     "<circle cx=\"11\" cy=\"11\" r=\"7.5\"/>"
     "<line x1=\"11\" y1=\"10.5\" x2=\"11\" y2=\"16\"/><line x1=\"11\" y1=\"7.4\" x2=\"11\" y2=\"8.1\"/>"},
    {"recent",
     "<circle cx=\"11\" cy=\"11\" r=\"7.5\"/>"
     "<polyline points=\"11,6.5 11,11.5 14.5,13.5\"/>"},
    {"star",
     "<polygon points=\"11,3.4 13.9,8.5 19.6,9.3 15.4,13.5 16.3,19.2 11,16.4 "
     "5.7,19.2 6.6,13.5 2.4,9.3 8.1,8.5\"/>"},
    {"play",
     "<polygon points=\"7.5,4.5 18,11 7.5,17.5\"/>"},
}};

}  // namespace

void register_app_icons() {
  for (const Entry &entry : kIcons) {
    au::icon::IconRegistry::register_icon(
        std::string{entry.name},
        au::icon::IconData::svg(wrap(entry.body), std::string{entry.name}));
  }
}

}  // namespace azgui
