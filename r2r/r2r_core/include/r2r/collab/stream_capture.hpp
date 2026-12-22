#pragma once
#include <functional>
#include <memory>
#include <mutex>
#include <map>
#include <string>
#include <string_view>
#include <nlohmann/json.hpp>

namespace r2r::collab {
class StreamCapture {
public:
    using Json = nlohmann::json;
    using Subscribe = std::function<std::shared_ptr<void>(const std::string&, std::function<void(std::string_view)>)>;
    using Fetch = std::function<bool(const std::string&, int, std::string&)>;
    using Lease = std::function<void(const std::string&, const Json&)>;
    StreamCapture() = default;
    ~StreamCapture();
    Json start(const std::string& root, const Json& options, const Json& channels, Subscribe subscribe, Lease lease, Fetch fetch = {});
    Json command(const std::string& root, const Json& options);
    void shutdown();
private:
    struct Recording;
    std::mutex mutex_;
    std::map<std::string, std::shared_ptr<Recording>> recordings_;
};
}
