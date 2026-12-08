/// @file src/cli/stdin_stage.h
/// @brief Stage `--stdin` bytes into a temporary file for the add pipeline (02 §4).

#pragma once

#include <string>

namespace az::cli {

/// @brief RAII temporary file holding stdin's bytes until the task finishes.
class StagedStdin {
  public:
    StagedStdin() = default;
    ~StagedStdin();
    StagedStdin(const StagedStdin &) = delete;
    auto operator=(const StagedStdin &) -> StagedStdin & = delete;

    /// @brief Copy stdin to a unique temporary file in binary mode.
    /// @param error Receives a reason when reading or writing fails.
    /// @return true when the file is complete and ready as a single input.
    auto stage(std::string &error) -> bool;

    /// @brief Path of the staged file (empty before `stage()` succeeds).
    [[nodiscard]] auto path() const -> const std::string & { return path_; }

  private:
    std::string path_;
};

}  // namespace az::cli
