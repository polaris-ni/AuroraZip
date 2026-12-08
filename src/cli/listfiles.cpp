#include "listfiles.h"

#include "az/fs/listfile.h"

auto az::cli::expand_listfiles(std::vector<std::string> &inputs) -> Result<void> {
    std::vector<std::string> expanded;
    expanded.reserve(inputs.size());
    for (const std::string &input : inputs) {
        if (input.front() != '@') {
            expanded.push_back(input);
            continue;
        }
        if (input.size() == 1) {
            return Result<void>::failure(
                make_error(AzErrorCode::CliOptionInvalid, "a list file needs a path after '@'"));
        }
        const std::string path = input.substr(1);
        auto parsed = fs::read_list_file(path);
        if (!parsed) {
            return Result<void>::failure(parsed.error());
        }
        expanded.insert(expanded.end(), parsed.value().paths.begin(), parsed.value().paths.end());
    }
    inputs.swap(expanded);
    return Result<void>::success();
}
