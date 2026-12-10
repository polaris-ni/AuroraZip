/// @file src/gui/journal.cpp
/// @brief Crash-recovery journal implementation (FR-GUI-11).

#include "gui/journal.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <system_error>

namespace azgui::journal {
namespace {

constexpr const char *kMarker = "AZJ1";
constexpr const char *kExtension = ".azj";

/// @brief Flatten a title onto one line so the header stays parseable.
auto flatten(const std::string &text) -> std::string {
  std::string out;
  out.reserve(text.size());
  for (const char ch : text) {
    out.push_back(ch == '\n' || ch == '\r' ? ' ' : ch);
  }
  return out;
}

/// @brief Remove trailing carriage returns from a header line.
auto trim_cr(std::string line) -> std::string {
  while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
    line.pop_back();
  }
  return line;
}

} // namespace

auto default_dir() -> std::filesystem::path {
  if (const char *local = std::getenv("LOCALAPPDATA"); local != nullptr && *local != '\0') {
    return std::filesystem::path{local} / "AuroraZip" / "journal";
  }
  return std::filesystem::temp_directory_path() / "AuroraZip" / "journal";
}

auto write(const std::filesystem::path &dir, const std::string &key,
           const std::string &title, const std::string &json) -> bool {
  if (key.empty() || json.empty()) {
    return false;
  }
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  if (ec) {
    return false;
  }
  const auto file = dir / (key + kExtension);
  const auto temp = dir / (key + ".tmp");

  std::ofstream out{temp, std::ios::binary | std::ios::trunc};
  if (!out) {
    return false;
  }
  out << kMarker << '\t' << flatten(title) << '\n' << json;
  out.close();
  if (!out) {
    std::filesystem::remove(temp, ec);
    return false;
  }
  std::filesystem::rename(temp, file, ec);
  if (ec) {
    std::filesystem::remove(temp, ec);
    return false;
  }
  return true;
}

auto scan(const std::filesystem::path &dir) -> std::vector<Record> {
  std::vector<Record> records;
  std::error_code ec;
  if (!std::filesystem::exists(dir, ec) || ec) {
    return records;
  }
  for (const auto &item : std::filesystem::directory_iterator{dir, ec}) {
    if (ec) {
      break;
    }
    if (!item.is_regular_file(ec) || item.path().extension() != kExtension) {
      continue;
    }
    std::ifstream in{item.path(), std::ios::binary};
    if (!in) {
      continue;
    }
    std::string header;
    std::getline(in, header);
    header = trim_cr(header);
    const std::size_t tab = header.find('\t');
    if (tab == std::string::npos || header.substr(0, tab) != kMarker) {
      continue;
    }
    std::ostringstream body;
    body << in.rdbuf();
    std::string json = body.str();
    if (json.empty()) {
      continue;
    }
    records.push_back(Record{.file = item.path(),
                             .title = header.substr(tab + 1),
                             .json = std::move(json)});
  }
  std::sort(records.begin(), records.end(), [](const Record &a, const Record &b) {
    return a.file.filename().string() > b.file.filename().string();
  });
  return records;
}

auto erase(const std::filesystem::path &file) -> bool {
  std::error_code ec;
  std::filesystem::remove(file, ec);
  return !ec;
}

void erase_all(const std::filesystem::path &dir) {
  std::error_code ec;
  if (!std::filesystem::exists(dir, ec) || ec) {
    return;
  }
  for (const auto &item : std::filesystem::directory_iterator{dir, ec}) {
    if (ec) {
      return;
    }
    if (item.is_regular_file(ec) && item.path().extension() == kExtension) {
      std::filesystem::remove(item.path(), ec);
    }
  }
}

} // namespace azgui::journal
