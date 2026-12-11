/// @file secure_erase.cpp
/// @brief 临时文件擦除（FR-SEC-07）：覆写随机模式后删除。
///
/// 只承诺「文件系统层面不再留有旧内容」：在 SSD/CoW/快照/日志文件系统上，覆写落点由
/// 闪存转换层决定，物理介质可能仍保留旧块——这类设备上擦除的强度等同于普通删除，文档
/// 不承诺物理擦除（05 §7）。
#include "az/pa/platform.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <vector>

namespace az::pa {
namespace {

constexpr std::size_t kChunk = 64 * 1024;

}  // namespace

auto secure_erase(const std::filesystem::path &file) -> Result<void> {
  std::error_code ec;
  const bool exists = std::filesystem::exists(file, ec);
  if (ec) {
    return Result<void>::failure(make_error(AzErrorCode::IoDiskFull,
                                           "secure_erase: cannot stat \"" + file.string() + "\"",
                                           "check the path permissions"));
  }
  if (!exists) {
    return Result<void>::success();  // 已经不在了：擦除的目的已达成。
  }
  const auto size = std::filesystem::file_size(file, ec);
  if (ec) {
    return Result<void>::failure(make_error(AzErrorCode::IoDiskFull,
                                           "secure_erase: cannot size \"" + file.string() + "\"",
                                           "check the path permissions"));
  }

  std::fstream io(file, std::ios::binary | std::ios::in | std::ios::out);
  if (!io) {
    return Result<void>::failure(make_error(AzErrorCode::IoDiskFull,
                                           "secure_erase: cannot open \"" + file.string() + "\"",
                                           "check the file permissions"));
  }
  std::vector<unsigned char> chunk(kChunk);
  std::uint64_t offset = 0;
  while (offset < size) {
    const auto take = static_cast<std::size_t>(
        std::min<std::uint64_t>(kChunk, size - offset));
    auto filled = fill_random(chunk.data(), take);
    if (!filled) {
      return Result<void>::failure(filled.error());
    }
    io.write(reinterpret_cast<const char *>(chunk.data()),
             static_cast<std::streamsize>(take));
    if (!io) {
      return Result<void>::failure(make_error(AzErrorCode::IoDiskFull,
                                             "secure_erase: overwrite failed for \"" +
                                                 file.string() + "\"",
                                             "check free space and permissions"));
    }
    offset += take;
  }
  io.flush();
  io.close();
  std::filesystem::resize_file(file, 0, ec);  // 先截断再删，缩小残留窗口。
  std::filesystem::remove(file, ec);
  if (ec) {
    return Result<void>::failure(make_error(AzErrorCode::IoDiskFull,
                                           "secure_erase: cannot remove \"" + file.string() + "\"",
                                           "delete it manually"));
  }
  return Result<void>::success();
}

}  // namespace az::pa
