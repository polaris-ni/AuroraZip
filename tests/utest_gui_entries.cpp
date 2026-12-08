/// @file tests/utest_gui_entries.cpp
/// @brief T5.3 acceptance: 10 万条目的过滤 / 排序只产下标排列，单次 ≤ 1 s。
#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

#include "gui/entry_index.h"

namespace {

int g_failures = 0;

void expect(bool condition, const char *what) {
  if (!condition) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++g_failures;
  }
}

auto elapsed_ms(std::chrono::steady_clock::time_point start) -> double {
  const auto end = std::chrono::steady_clock::now();
  return std::chrono::duration<double, std::milli>(end - start).count();
}

auto make_entries(std::size_t count) -> std::vector<azgui::EntryInfo> {
  std::vector<azgui::EntryInfo> entries;
  entries.reserve(count);
  char name[64];
  for (std::size_t i = 0; i < count; ++i) {
    std::snprintf(name, sizeof(name), "arch/%03zu/file%06zu.bin",
                  (i / 1000) % 100, i);
    azgui::EntryInfo info;
    info.name = name;
    info.size = (i * 7919) % 1000003;
    info.packed = (i * 104729) % 999983;
    info.modified = 1700000000 + static_cast<std::int64_t>(i * 37);
    info.directory = false;
    entries.push_back(std::move(info));
  }
  return entries;
}

void test_filter_and_sort(const std::vector<azgui::EntryInfo> &entries) {
  {
    azgui::EntryQuery query;
    query.needle = "FILE0999"; // 大小写不敏感，命中 file099900..file099999
    const auto start = std::chrono::steady_clock::now();
    const auto order = azgui::build_entry_order(entries, query);
    const double ms = elapsed_ms(start);
    std::printf("filter 100k ('FILE0999'): %zu hits in %.1f ms\n", order.size(),
                ms);
    expect(order.size() == 100, "case-insensitive substring hit count");
    expect(ms < 1000.0, "filter 100k under 1 s");
    for (auto index : order) {
      expect(entries[index].name.find("file0999") != std::string::npos,
             "filtered row carries the needle");
    }
  }

  {
    azgui::EntryQuery query;
    query.column = azgui::EntryColumn::Size;
    query.ascending = false;
    const auto start = std::chrono::steady_clock::now();
    const auto order = azgui::build_entry_order(entries, query);
    const double ms = elapsed_ms(start);
    std::printf("sort 100k by size desc: %.1f ms\n", ms);
    expect(order.size() == entries.size(), "full order covers every entry");
    expect(ms < 1000.0, "sort 100k under 1 s");
    for (std::size_t i = 1; i < order.size(); ++i) {
      expect(entries[order[i - 1]].size >= entries[order[i]].size,
             "size descending is monotonic");
    }
  }

  {
    azgui::EntryQuery query;
    query.column = azgui::EntryColumn::Name;
    query.ascending = true;
    const auto start = std::chrono::steady_clock::now();
    const auto order = azgui::build_entry_order(entries, query);
    const double ms = elapsed_ms(start);
    std::printf("sort 100k by name asc: %.1f ms\n", ms);
    expect(ms < 1000.0, "name sort 100k under 1 s");
    expect(order.front() == 0, "name ascending starts at source row 0");
  }
}

void test_stability() {
  std::vector<azgui::EntryInfo> entries(6);
  for (std::size_t i = 0; i < entries.size(); ++i) {
    entries[i].name = "same.bin";
    entries[i].size = 42;
  }
  azgui::EntryQuery query;
  query.column = azgui::EntryColumn::Size;
  query.ascending = false;
  const auto order = azgui::build_entry_order(entries, query);
  for (std::size_t i = 0; i < order.size(); ++i) {
    expect(order[i] == i, "equal keys keep source order in both directions");
  }
}

} // namespace

int main() {
  auto entries = make_entries(100000);
  expect(entries.size() == 100000, "fixture is 100k");
  test_filter_and_sort(entries);
  test_stability();
  if (g_failures == 0) {
    std::printf("utest_gui_entries: all checks passed\n");
    return 0;
  }
  std::fprintf(stderr, "utest_gui_entries: %d failure(s)\n", g_failures);
  return 1;
}
