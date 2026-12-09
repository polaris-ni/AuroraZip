/// @file src/gui/entry_index.h
/// @brief 条目列表的纯数据索引：过滤与排序只产出下标排列，不复制条目（03-gui.md
/// §3 AZ-GUI-02）。
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace azgui {

/// @brief 一个档案条目的展示所需字段（UI 侧快照，不依赖引擎类型）。
struct EntryInfo {
  std::string name;          ///< 完整路径（UTF-8）。
  std::uint64_t size = 0;    ///< 原始字节数。
  std::uint64_t packed = 0;  ///< 压缩后字节数；未知为 0。
  std::int64_t modified = 0; ///< 修改时间（epoch 秒）。
  bool directory = false;    ///< 目录条目。
  bool encrypted = false;    ///< 条目载荷加密（列表锁标记用）。
};

/// @brief 表头排序键。
enum class EntryColumn : std::uint8_t {
  Name = 0, ///< 名称（大小写不敏感字典序）。
  Size,     ///< 原始大小。
  Packed,   ///< 压缩后大小。
  Modified  ///< 修改时间。
};

/// @brief 一次视图刷新参数。
struct EntryQuery {
  std::string needle;                     ///< 增量搜索词；空 = 不过滤。
  EntryColumn column = EntryColumn::Name; ///< 排序键。
  bool ascending = true;                  ///< 升序 / 降序。
};

/// @brief 先过滤、再排序，返回源条目的下标排列。
///
/// 只分配一枚 `uint32_t` 下标 vector；条目本体按 const 引用读取，不复制。
/// @param entries 源条目（档案加载后不变）。
/// @param query 过滤与排序参数。
/// @return 命中条目的下标排列；同键按源序稳定。
[[nodiscard]] auto build_entry_order(const std::vector<EntryInfo> &entries,
                                     const EntryQuery &query)
    -> std::vector<std::uint32_t>;

} // namespace azgui
