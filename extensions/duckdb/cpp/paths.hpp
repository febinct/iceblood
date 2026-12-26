#pragma once
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace ibcpp {
struct OpenFileInfo {
    std::string path;
    std::shared_ptr<void> extended_info;
};
static_assert(sizeof(OpenFileInfo) == 48);

namespace paths {
std::string local(const std::string &path, void *opener = nullptr);
std::string home(void *opener = nullptr);
std::string expand(const std::string &path, void *opener = nullptr);
std::string canonical(const std::string &path, bool legacy = false, void *opener = nullptr);
bool absolute(const std::string &path);
bool directory_exists(const std::string &path, void *opener = nullptr);
bool file_exists(const std::string &path, void *opener = nullptr);
bool is_pipe(const std::string &path, void *opener = nullptr);
bool list(const std::string &path, const std::function<void(const std::string &, bool)> &callback,
          void *opener = nullptr);
std::vector<OpenFileInfo> glob(const std::string &path, bool legacy = false, void *opener = nullptr);
}
}
