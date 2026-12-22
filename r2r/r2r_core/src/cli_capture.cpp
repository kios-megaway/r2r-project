#include "cli_capture.hpp"
#include "r2r/transport/stream_sha256.hpp"
#include <fcntl.h>
#include <unistd.h>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <set>
#include <filesystem>

int r2r::cli::run_capture(r2r::core::IDaemonClient& client, std::istream& args, bool json_mode) {
    using Json = nlohmann::json;
    std::string temporary;
    try {
        std::string action, id, file; args >> action;
        const std::set<std::string> actions = {"channels", "start", "list", "status", "stop", "read", "export", "delete"};
        if (!actions.count(action)) throw std::invalid_argument("Usage: capture start SESSION --channel STEP:PORT [--channel STEP:PORT] | list | status|stop|read|delete ID | export ID --out FILE");
        r2r::core::DaemonCommand request; request.command = "channel_capture"; request.params = {{"action", action}};
        if (action != "list") {
            if (!(args >> std::quoted(id)) || id.empty()) throw std::invalid_argument("Missing session/capture ID");
            request.params[(action == "start" || action == "channels") ? "session_id" : "capture_id"] = id;
        }
        if (action == "start") request.params["channels"] = Json::array();
        for (std::string option; args >> option;) {
            std::string value; if (!(args >> std::quoted(value))) throw std::invalid_argument("Missing option value");
            if (option == "--channel" && action == "start") {
                auto colon = value.rfind(':'); if (colon == std::string::npos || !colon || colon + 1 == value.size()) throw std::invalid_argument("channel must be STEP:PORT");
                request.params["channels"].push_back({{"step_id", value.substr(0, colon)}, {"port", value.substr(colon + 1)}});
            } else if (option == "--out" && action == "export") file = value;
            else if (option == "--session" && action == "list") request.params["session_id"] = value;
            else {
                const std::map<std::string, std::string> names = {{"--duration-ms", "duration_ms"}, {"--max-hz", "max_hz"}, {"--max-bytes", "max_storage_bytes"},
                    {"--sample-bytes", "max_sample_bytes"}, {"--queue-bytes", "queue_bytes"}, {"--max-frames", "max_frames"}, {"--after", "after"}, {"--limit", "limit"}, {"--offset", "offset"}};
                auto found = names.find(option); if (found == names.end()) throw std::invalid_argument("Unknown capture option: " + option);
                if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos) throw std::invalid_argument("Invalid numeric option");
                request.params[found->second] = std::stoull(value);
            }
        }
        auto call = [&](const Json& params) {
            request.params = params; const auto response = client.send_command(request);
            if (!response.success) throw std::runtime_error(response.message);
            return response.data;
        };
        auto result = call(request.params);
        if (action == "export" && !file.empty()) {
            temporary = file + ".part.XXXXXX";
            std::vector<char> name(temporary.begin(), temporary.end()); name.push_back(0);
            int fd = ::mkstemp(name.data()); if (fd < 0) throw std::runtime_error("Cannot create export file");
            temporary = name.data();
            r2r::transport::StreamSha256 digest;
            size_t offset = 0;
            try {
                while (true) {
                    auto page = call({{"action", "download"}, {"capture_id", id}, {"offset", offset}, {"limit", 131072}});
                    const auto encoded = page.at("data").get<std::string>();
                    if (encoded.size() % 2) throw std::runtime_error("Invalid capture segment");
                    std::string bytes; bytes.reserve(encoded.size() / 2);
                    auto digit = [](char c) -> int { if (c >= '0' && c <= '9') return c - '0'; if (c >= 'a' && c <= 'f') return c - 'a' + 10; throw std::runtime_error("Invalid hex segment"); };
                    for (size_t i = 0; i < encoded.size(); i += 2) bytes += char(digit(encoded[i]) * 16 + digit(encoded[i + 1]));
                    if (page.at("offset") != offset || page.at("next_offset") != offset + bytes.size() || page.at("total_bytes") != result.at("size_bytes")) throw std::runtime_error("Capture segment mismatch");
                    size_t done = 0; while (done < bytes.size()) { auto n = ::write(fd, bytes.data() + done, bytes.size() - done); if (n < 0 && errno == EINTR) continue; if (n <= 0) throw std::runtime_error("Export write failed"); done += n; }
                    digest.update(bytes.data(), bytes.size()); offset += bytes.size();
                    if (!page.at("has_more").get<bool>()) break;
                    if (bytes.empty()) throw std::runtime_error("Empty capture segment");
                }
                if (offset != result.at("size_bytes") || digest.finalize() != result.at("sha256")) throw std::runtime_error("Capture checksum mismatch");
                if (::fsync(fd)) throw std::runtime_error("Export sync failed"); ::close(fd); fd = -1;
                if (::link(temporary.c_str(), file.c_str())) throw std::runtime_error("Destination exists or cannot be installed");
                ::unlink(temporary.c_str()); temporary.clear(); result["saved_to"] = file;
            } catch (...) { if (fd >= 0) ::close(fd); throw; }
        }
        if (json_mode) std::cout << Json({{"success", true}, {"data", result}}).dump() << '\n';
        else std::cout << result.dump(2) << '\n';
        return 0;
    } catch (const std::exception& e) {
        if (!temporary.empty()) ::unlink(temporary.c_str());
        std::cerr << e.what() << '\n'; return 2;
    }
}
