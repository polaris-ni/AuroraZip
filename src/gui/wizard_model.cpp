/// @file src/gui/wizard_model.cpp
/// @brief 压缩向导模型实现。
#include "gui/wizard_model.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <string_view>

namespace azgui {
namespace {

auto trim(std::string_view text) -> std::string {
  std::size_t begin = 0;
  std::size_t end = text.size();
  while (begin < end &&
         std::isspace(static_cast<unsigned char>(text[begin])) != 0) {
    ++begin;
  }
  while (end > begin &&
         std::isspace(static_cast<unsigned char>(text[end - 1])) != 0) {
    --end;
  }
  return std::string{text.substr(begin, end - begin)};
}

auto ascii_lower(std::string_view text) -> std::string {
  std::string out{text};
  for (char &c : out) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return out;
}

auto ends_with(std::string_view text, std::string_view suffix) -> bool {
  return text.size() >= suffix.size() &&
         text.substr(text.size() - suffix.size()) == suffix;
}

/// @brief 大小单位解析：`700m` / `4g` / `1024`（字节）。
auto parse_size(const std::string &text) -> bool {
  const std::string value = ascii_lower(trim(text));
  if (value.empty()) {
    return false;
  }
  std::size_t digits = 0;
  while (digits < value.size() &&
         std::isdigit(static_cast<unsigned char>(value[digits])) != 0) {
    ++digits;
  }
  if (digits == 0) {
    return false;
  }
  std::string_view suffix{value};
  suffix.remove_prefix(digits);
  if (suffix.empty()) {
    return true;
  }
  if (suffix == "k" || suffix == "kb" || suffix == "m" || suffix == "mb" ||
      suffix == "g" || suffix == "gb") {
    return true;
  }
  return false;
}

/// @brief 字典大小的可接受范围：64 KiB..1 GiB（01-zipcore FR-CMP-02）。
auto dict_in_range(const std::string &text) -> bool {
  const std::string value = ascii_lower(trim(text));
  if (value.empty()) {
    return true;
  }
  std::size_t digits = 0;
  while (digits < value.size() &&
         std::isdigit(static_cast<unsigned char>(value[digits])) != 0) {
    ++digits;
  }
  if (digits == 0) {
    return false;
  }
  unsigned long long number = 0;
  for (std::size_t i = 0; i < digits; ++i) {
    number = number * 10ULL + static_cast<unsigned long long>(value[i] - '0');
    if (number > 1024ULL * 1024ULL * 1024ULL) {
      return false;
    }
  }
  std::string_view suffix{value};
  suffix.remove_prefix(digits);
  unsigned long long bytes = number;
  if (suffix == "k" || suffix == "kb") {
    bytes = number * 1024ULL;
  } else if (suffix == "m" || suffix == "mb") {
    bytes = number * 1024ULL * 1024ULL;
  } else if (suffix == "g" || suffix == "gb") {
    bytes = number * 1024ULL * 1024ULL * 1024ULL;
  } else if (!suffix.empty()) {
    return false;
  }
  constexpr unsigned long long kMin = 64ULL * 1024ULL;
  constexpr unsigned long long kMax = 1024ULL * 1024ULL * 1024ULL;
  return bytes >= kMin && bytes <= kMax;
}

auto quote_escaped(const std::string &text) -> std::string {
  std::string out{"\""};
  for (const char c : text) {
    if (c == '"') {
      out += "\\\"";
    } else {
      out += c;
    }
  }
  out += '"';
  return out;
}

auto quote_always(const std::string &text) -> std::string {
  return quote_escaped(text);
}

auto quote_arg(const std::string &text) -> std::string {
  const bool needs_quotes = text.find_first_of(" \t\"") != std::string::npos;
  if (!needs_quotes) {
    return text;
  }
  return quote_escaped(text);
}

auto action_flag(az::AzAction action) -> const char * {
  switch (action) {
  case az::AzAction::Add:
    return "-a";
  case az::AzAction::Update:
    return "-u";
  case az::AzAction::Sync:
    return "-s";
  case az::AzAction::Delete:
    return "-d";
  case az::AzAction::Extract:
    return "-x";
  case az::AzAction::ExtractFlat:
    return "-e";
  case az::AzAction::List:
    return "-l";
  case az::AzAction::Test:
    return "-t";
  case az::AzAction::Benchmark:
    return "-b";
  case az::AzAction::Checksum:
    return "-c";
  case az::AzAction::Info:
    return "-i";
  }
  return "-a";
}

} // namespace

auto WizardErrors::first() const -> WizardErrorCode {
  if (archive != WizardErrorCode::None) {
    return archive;
  }
  if (inputs != WizardErrorCode::None) {
    return inputs;
  }
  if (password != WizardErrorCode::None) {
    return password;
  }
  if (volume != WizardErrorCode::None) {
    return volume;
  }
  if (threads != WizardErrorCode::None) {
    return threads;
  }
  if (dict != WizardErrorCode::None) {
    return dict;
  }
  return level;
}

auto format_slug(WizardFormat format) -> const char * {
  switch (format) {
  case WizardFormat::Zip:
    return "zip";
  case WizardFormat::SevenZip:
    return "7z";
  case WizardFormat::Tar:
    return "tar";
  case WizardFormat::Zstd:
    return "zstd";
  }
  return "zip";
}

auto format_extension(WizardFormat format) -> const char * {
  switch (format) {
  case WizardFormat::Zip:
    return ".zip";
  case WizardFormat::SevenZip:
    return ".7z";
  case WizardFormat::Tar:
    return ".tar";
  case WizardFormat::Zstd:
    return ".zst";
  }
  return ".zip";
}

auto validate_wizard(const WizardValues &values) -> WizardErrors {
  WizardErrors errors;

  const std::string archive = trim(values.archive);
  if (archive.empty()) {
    errors.archive = WizardErrorCode::ArchiveRequired;
  } else {
    const std::string extension = format_extension(values.format);
    if (!ends_with(ascii_lower(archive), extension)) {
      errors.archive = WizardErrorCode::ArchiveExtension;
      errors.extension = extension;
    }
  }

  if (values.inputs.empty()) {
    errors.inputs = WizardErrorCode::InputsRequired;
  } else {
    for (const std::string &input : values.inputs) {
      if (trim(input).empty()) {
        errors.inputs = WizardErrorCode::InputsEmpty;
        break;
      }
    }
  }

  if (values.encrypt) {
    if (values.password.empty()) {
      errors.password = WizardErrorCode::PasswordRequired;
    } else if (values.password != values.confirm) {
      errors.password = WizardErrorCode::PasswordMismatch;
    } else if (values.encrypt_names &&
               values.format != WizardFormat::SevenZip) {
      errors.password = WizardErrorCode::HeaderNeeds7z;
    }
  } else if (values.encrypt_names) {
    errors.password = WizardErrorCode::EncryptionNotEnabled;
  }

  if (!values.volume.empty() && !parse_size(values.volume)) {
    errors.volume = WizardErrorCode::VolumeFormat;
  }
  if (values.threads < 0 || values.threads > 256) {
    errors.threads = WizardErrorCode::ThreadsRange;
  }
  if (!dict_in_range(values.dict)) {
    errors.dict = WizardErrorCode::DictRange;
  }
  if (values.level < 0 || values.level > 9) {
    errors.level = WizardErrorCode::LevelRange;
  }
  return errors;
}

auto build_wizard_job(const WizardValues &values) -> az::JobSpec {
  az::JobSpec job;
  job.action = az::AzAction::Add;
  job.archive = trim(values.archive);
  job.inputs = values.inputs;
  job.format = format_slug(values.format);
  job.level = values.level;
  job.threads = values.threads;
  job.dict = trim(values.dict);
  job.solid = values.solid;
  job.volume = trim(values.volume);
  job.post_action = values.post_action;
  job.comment = trim(values.comment);
  job.include_patterns = values.include_patterns;
  job.exclude_patterns = values.exclude_patterns;
  return job;
}

auto render_cli_command(const az::JobSpec &job, bool prompt_password)
    -> std::string {
  std::string command = "aurorazip ";
  command += action_flag(job.action);
  command += " --level " + std::to_string(job.level);
  if (!job.format.empty()) {
    command += " --format " + job.format;
  }
  if (!job.preset.empty()) {
    command += " --preset " + job.preset;
  }
  if (job.solid) {
    command += " --solid";
  }
  if (job.threads > 0) {
    command += " --threads " + std::to_string(job.threads);
  }
  if (!job.dict.empty()) {
    command += " --dict " + quote_arg(job.dict);
  }
  if (!job.volume.empty()) {
    command += " --volume " + quote_arg(job.volume);
  }
  if (prompt_password) {
    command += " -p";
  }
  if (!job.post_action.empty() && job.post_action != "none") {
    command += " --post-action " + job.post_action;
  }
  for (const std::string &pattern : job.include_patterns) {
    command += " --include " + quote_always(pattern);
  }
  for (const std::string &pattern : job.exclude_patterns) {
    command += " --exclude " + quote_always(pattern);
  }
  command += " " + quote_arg(job.archive);
  for (const std::string &input : job.inputs) {
    command += " " + quote_arg(input);
  }
  return command;
}

auto wizard_cli_mirror(const WizardValues &values) -> std::string {
  return render_cli_command(build_wizard_job(values),
                            values.encrypt && !values.password.empty());
}

auto parse_pattern_lines(const std::string &text) -> std::vector<std::string> {
  std::vector<std::string> patterns;
  std::string token;
  for (const char c : text) {
    if (c == '\n' || c == ',' || c == ';') {
      const std::string cleaned = trim(token);
      if (!cleaned.empty()) {
        patterns.push_back(cleaned);
      }
      token.clear();
    } else {
      token += c;
    }
  }
  const std::string cleaned = trim(token);
  if (!cleaned.empty()) {
    patterns.push_back(cleaned);
  }
  return patterns;
}

} // namespace azgui
