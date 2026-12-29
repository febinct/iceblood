#pragma once

#include <string>

namespace ibcpp {

// Report the dependency the dynamic loader actually rejected. The worker
// inherits the caller's library search path. Do not probe a GPU at startup.
inline std::string runtime_error_message(const std::string &package, const std::string &reason) {
    // FAISS 0.12.2 declares MoveToGPUBind with vector<Identifier> but
    // defines it with vector<string>. This callback belongs to the package.
    auto symbol = reason.find(": undefined symbol: ");
    if (package == "faiss" && symbol != std::string::npos &&
        reason.find("MoveToGPUBind", symbol) != std::string::npos &&
        reason.find("Identifier", symbol) != std::string::npos)
        return "faiss needs a package built with a matching MoveToGPUBind signature (vector<Identifier>): " + reason;

    auto library = reason.substr(0, reason.find(':'));
    auto needs = [&](const char *soname) {
        return library == soname || library.rfind(std::string(soname) + ".", 0) == 0;
    };
    if (needs("libnvidia-ml.so"))
        return package + " needs NVIDIA Management Library (NVML) from the driver in the worker search path: " + reason;
    if (needs("libcuda.so"))
        return package + " needs the NVIDIA CUDA driver in the worker search path: " + reason;
    if (needs("libcudart.so") || needs("libcublas.so") || needs("libcublasLt.so") || needs("libcusolver.so") ||
        needs("libcusparse.so") || needs("libnvrtc.so") || needs("libnvJitLink.so") || needs("libcurand.so") ||
        needs("libcufft.so"))
        return package + " needs matching CUDA runtime libraries in the worker search path: " + reason;
    return reason;
}

} // namespace ibcpp
