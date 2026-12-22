#include "r2r/core/packaged_runtime.hpp"
#include "r2r/core/runtime_libraries.hpp"
#include <nlohmann/json.hpp>
#include <iostream>
#include <unistd.h>

int main(int argc, char** argv) {
    try {
        if (r2r::core::PackagedRuntime::prepare_libraries(argc, argv)) return 0;
        if (argc == 3 && std::string(argv[1]) == "--inspect") {
            const auto library = r2r::core::read_runtime_library(argv[2]);
            if (!library) { std::cout << "null\n"; return 0; }
            std::cout << nlohmann::json{{"machine", library->machine}, {"versions", library->versions}} << '\n';
        } else if (argc >= 5 && std::string(argv[1]) == "--select") {
            std::vector<std::filesystem::path> directories(argv + 4, argv + argc);
            const auto selected = r2r::core::select_runtime_libraries(argv[2], argv[3], directories);
            std::cout << (selected ? nlohmann::json(*selected) : nlohmann::json(nullptr)) << '\n';
        } else {
            nlohmann::json arguments = nlohmann::json::array();
            for (int i = 1; i < argc; ++i) arguments.push_back(argv[i]);
            const char* preload = std::getenv("LD_PRELOAD");
            std::cout << nlohmann::json{{"pid", getpid()}, {"preload", preload ? preload : ""},
                                      {"arguments", arguments}} << '\n';
        }
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 2;
    }
}
