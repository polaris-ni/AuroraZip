/// @file src/gui/entry_index.cpp
/// @brief 条目过滤 / 排序的纯逻辑实现。
#include "gui/entry_index.h"

#include <algorithm>
#include <cctype>
#include <string_view>

namespace azgui {
namespace {

/// @brief 单字节 ASCII 小写；UTF-8 非 ASCII 字节原样保留。
auto fold_byte(unsigned char c) -> unsigned char {
  return static_cast<unsigned char>(std::tolower(c));
}

/// @brief 大小写不敏感子串匹配（逐字节，不分配临时串）。
auto contains_folded(std::string_view haystack, std::string_view needle)
    -> bool {
  if (needle.empty()) {
    return true;
  }
  if (needle.size() > haystack.size()) {
    return false;
  }
  for (std::size_t start = 0; start + needle.size() <= haystack.size();
       ++start) {
    bool matched = true;
    for (std::size_t i = 0; i < needle.size(); ++i) {
      if (fold_byte(static_cast<unsigned char>(haystack[start + i])) !=
          fold_byte(static_cast<unsigned char>(needle[i]))) {
        matched = false;
        break;
      }
    }
    if (matched) {
      return true;
    }
  }
  return false;
}

/// @brief 名称排序：大小写不敏感的字典序，再按原始字节稳定区分。
auto name_less(std::string_view lhs, std::string_view rhs) -> bool {
  const std::size_t common = std::min(lhs.size(), rhs.size());
  for (std::size_t i = 0; i < common; ++i) {
    const auto lc = fold_byte(static_cast<unsigned char>(lhs[i]));
    const auto rc = fold_byte(static_cast<unsigned char>(rhs[i]));
    if (lc != rc) {
      return lc < rc;
    }
  }
  return lhs.size() < rhs.size();
}

} // namespace

auto build_entry_order(const std::vector<EntryInfo> &entries,
                       const EntryQuery &query) -> std::vector<std::uint32_t> {
  std::vector<std::uint32_t> order;
  order.reserve(entries.size());
  for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(entries.size());
       ++i) {
    if (contains_folded(entries[i].name, query.needle)) {
      order.push_back(i);
    }
  }

  const bool ascending = query.ascending;
  std::stable_sort(
      order.begin(), order.end(),
      [&entries, &query, ascending](std::uint32_t lhs_i, std::uint32_t rhs_i) {
        const EntryInfo &lhs = entries[lhs_i];
        const EntryInfo &rhs = entries[rhs_i];
        bool less = false;
        bool equal_key = false;
        switch (query.column) {
        case EntryColumn::Name:
          less = name_less(lhs.name, rhs.name);
          equal_key =
              !name_less(lhs.name, rhs.name) && !name_less(rhs.name, lhs.name);
          break;
        case EntryColumn::Size:
          less = lhs.size < rhs.size;
          equal_key = lhs.size == rhs.size;
          break;
        case EntryColumn::Packed:
          less = lhs.packed < rhs.packed;
          equal_key = lhs.packed == rhs.packed;
          break;
        case EntryColumn::Modified:
          less = lhs.modified < rhs.modified;
          equal_key = lhs.modified == rhs.modified;
          break;
        }
        if (equal_key) {
          return false; // stable_sort 保留源序（升降序都稳定）
        }
        return ascending ? less : !less;
      });

  return order;
}

} // namespace azgui
