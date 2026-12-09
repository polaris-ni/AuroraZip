/// @file tests/utest_gui_wizard.cpp
/// @brief T5.4 acceptance: 向导字段校验、JobSpec 编译与等价 CLI 反显。
#include <cstdio>
#include <string>
#include <vector>

#include "gui/wizard_model.h"

namespace {

int g_failures = 0;

void expect(bool condition, const char *what) {
  if (!condition) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++g_failures;
  }
}

auto make_valid() -> azgui::WizardValues {
  azgui::WizardValues values;
  values.archive = "D:/out/photos-2026.zip";
  values.format = azgui::WizardFormat::Zip;
  values.level = 5;
  values.inputs = {"D:/raw", "D:/edited"};
  return values;
}

void test_validation() {
  auto values = make_valid();
  expect(azgui::validate_wizard(values).ok(), "a complete form passes");

  values.archive = "D:/out/photos-2026.7z";
  expect(azgui::validate_wizard(values).archive ==
             azgui::WizardErrorCode::ArchiveExtension,
         "extension must match the selected container");

  values = make_valid();
  values.inputs.clear();
  expect(azgui::validate_wizard(values).inputs ==
             azgui::WizardErrorCode::InputsRequired,
         "empty input set is rejected");

  values = make_valid();
  values.encrypt = true;
  values.password = "secret";
  values.confirm = "secret2";
  expect(azgui::validate_wizard(values).password ==
             azgui::WizardErrorCode::PasswordMismatch,
         "password confirmation must match");

  values.confirm = "secret";
  values.encrypt_names = true;
  expect(azgui::validate_wizard(values).password ==
             azgui::WizardErrorCode::HeaderNeeds7z,
         "zip cannot encrypt names");

  values.format = azgui::WizardFormat::SevenZip;
  values.archive = "D:/out/photos-2026.7z";
  expect(azgui::validate_wizard(values).ok(), "7z accepts header encryption");

  values = make_valid();
  values.volume = "700MB";
  expect(azgui::validate_wizard(values).ok(), "volume suffix is casefolded");

  values.volume = "large";
  expect(azgui::validate_wizard(values).volume ==
             azgui::WizardErrorCode::VolumeFormat,
         "non-numeric volume is rejected");

  values.threads = 300;
  expect(azgui::validate_wizard(values).threads ==
             azgui::WizardErrorCode::ThreadsRange,
         "thread count upper bound");

  values = make_valid();
  values.dict = "16m";
  expect(azgui::validate_wizard(values).ok(), "16m dictionary is accepted");
  values.dict = "32k";
  expect(azgui::validate_wizard(values).dict ==
             azgui::WizardErrorCode::DictRange,
         "dictionary below 64 KiB is rejected");

  values = make_valid();
  values.level = 10;
  expect(azgui::validate_wizard(values).level ==
             azgui::WizardErrorCode::LevelRange,
         "level outside 0..9 is rejected");
}

void test_jobspec_compile() {
  auto values = make_valid();
  values.format = azgui::WizardFormat::SevenZip;
  values.archive = "D:/out/photos-2026.7z";
  values.level = 7;
  values.threads = 4;
  values.dict = "16m";
  values.solid = true;
  values.volume = "4g";
  values.post_action = "sleep";
  values.comment = "release build";
  values.include_patterns = {"*.jpg"};
  values.exclude_patterns = {"*.tmp"};

  auto job = azgui::build_wizard_job(values);
  expect(job.action == az::AzAction::Add, "wizard always compiles an add job");
  expect(job.archive == "D:/out/photos-2026.7z", "archive is carried over");
  expect(job.inputs == values.inputs, "inputs are carried over");
  expect(job.format == "7z", "format slug is carried over");
  expect(job.level == 7, "level is carried over");
  expect(job.threads == 4, "thread count is carried over");
  expect(job.dict == "16m", "dictionary is carried over");
  expect(job.solid, "solid flag is carried over");
  expect(job.volume == "4g", "volume is carried over");
  expect(job.post_action == "sleep", "post action is carried over");
  expect(job.comment == "release build", "comment is carried over");
  expect(job.include_patterns.size() == 1, "include pattern is carried over");
  expect(job.exclude_patterns.size() == 1, "exclude pattern is carried over");
  expect(job.password == nullptr, "the model never carries a password");
  expect(job.validate().ok(), "compiled job passes its own validation");
  expect(job.to_json().find("secret") == std::string::npos,
         "serialized job contains no secret");
}

void test_cli_mirror() {
  auto values = make_valid();
  values.archive = "D:/out/my photos.zip";
  values.volume = "700m";
  values.solid = true;
  values.threads = 8;
  values.dict = "32m";
  values.include_patterns = {"*.jpg"};
  values.post_action = "shutdown";

  const std::string command = azgui::wizard_cli_mirror(values);
  expect(command.rfind("aurorazip -a", 0) == 0,
         "mirror starts with the add action");
  expect(command.find("--level 5") != std::string::npos, "level is mirrored");
  expect(command.find("--format zip") != std::string::npos,
         "format is mirrored");
  expect(command.find("--solid") != std::string::npos, "solid is mirrored");
  expect(command.find("--threads 8") != std::string::npos,
         "threads are mirrored");
  expect(command.find("--dict 32m") != std::string::npos,
         "dictionary is mirrored");
  expect(command.find("--volume 700m") != std::string::npos,
         "volume is mirrored");
  expect(command.find("--include \"*.jpg\"") != std::string::npos,
         "include pattern is mirrored");
  expect(command.find("--post-action shutdown") != std::string::npos,
         "post action is mirrored");
  expect(command.find("\"D:/out/my photos.zip\"") != std::string::npos,
         "archive with spaces is quoted");
  expect(command.find(" -p ") == std::string::npos,
         "plaintext job has no password prompt");

  values.encrypt = true;
  values.password = "secret";
  values.confirm = "secret";
  const std::string encrypted = azgui::wizard_cli_mirror(values);
  expect(encrypted.find(" -p ") != std::string::npos,
         "encrypted job mirrors a bare password prompt");
  expect(encrypted.find("secret") == std::string::npos,
         "the password never enters the command string");
}

void test_pattern_parsing() {
  const auto patterns = azgui::parse_pattern_lines(" *.jpg\n*.png, *.gif;  ");
  expect(patterns.size() == 3,
         "patterns split on newline, comma and semicolon");
  expect(patterns[0] == "*.jpg", "leading whitespace is trimmed");
  expect(patterns[2] == "*.gif", "trailing separator yields no empty entry");
}

} // namespace

int main() {
  test_validation();
  test_jobspec_compile();
  test_cli_mirror();
  test_pattern_parsing();
  if (g_failures == 0) {
    std::printf("utest_gui_wizard: all checks passed\n");
    return 0;
  }
  std::fprintf(stderr, "utest_gui_wizard: %d failure(s)\n", g_failures);
  return 1;
}
