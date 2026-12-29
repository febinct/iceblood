#include "runtime.hpp"
#include <cassert>

using ibcpp::runtime_error_message;

int main() {
    // Linker errors must survive intact, including the SONAME and ABI.
    const std::string bind = "faiss.duckdb_extension: undefined symbol: "
        "_ZN6duckdb13MoveToGPUBindERNS_13ClientContextERNS_22TableFunctionBindInput"
        "ERNS_6vectorINS_11LogicalTypeELb1ESaIS5_EEERNS4_INS_10IdentifierELb1ESaIS9_EEE";
    auto faiss = runtime_error_message("faiss", bind);
    assert(faiss.find("matching MoveToGPUBind signature") != std::string::npos);
    assert(faiss.find(bind) != std::string::npos);
    assert(runtime_error_message("other", bind) == bind);
    const std::string unknown = "faiss.duckdb_extension: undefined symbol: other";
    assert(runtime_error_message("faiss", unknown) == unknown);

    const std::string missing = ": cannot open shared object file: No such file or directory";
    for (const auto &package : {"sirius_cuda12", "sirius_cuda13"}) {
        auto nvml = runtime_error_message(package, "libnvidia-ml.so.1" + missing);
        assert(nvml.find(package) == 0 && nvml.find("NVML") != std::string::npos);
        assert(nvml.find("libnvidia-ml.so.1" + missing) != std::string::npos);
        auto driver = runtime_error_message(package, "libcuda.so.1" + missing);
        assert(driver.find("CUDA driver") != std::string::npos && driver.find("NVML") == std::string::npos);
        for (auto soname : {"libcudart.so.12", "libnvJitLink.so.13", "libcublasLt.so.12"}) {
            auto detail = runtime_error_message(package, soname + missing);
            assert(detail.find("CUDA runtime") != std::string::npos);
            assert(detail.find(soname + missing) != std::string::npos);
        }
        assert(runtime_error_message(package, "libcuda.sound" + missing) == "libcuda.sound" + missing);
    }
}
