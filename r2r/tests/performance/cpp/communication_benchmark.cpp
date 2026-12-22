#include "benchmark_host.hpp"
#include <algorithm>
#include <csignal>
#include <deque>
#include <filesystem>
#include <fstream>
#include <future>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <r2r/ros.hpp>
#ifndef R2R_BENCHMARK_WORKER
#include <r2r_benchmark_interfaces/action/run.hpp>
#include <r2r_benchmark_interfaces/srv/echo.hpp>
#include <rclcpp/rclcpp.hpp>
#include <rclcpp_action/rclcpp_action.hpp>
#include <rmw/rmw.h>
#include <std_msgs/msg/string.hpp>
#endif
#include <set>
#include <spdlog/spdlog.h>
#include <sstream>
#include <unistd.h>

using Clock = std::chrono::steady_clock;
using Json = r2r::Json;
#ifndef R2R_BENCHMARK_WORKER
using Echo = r2r_benchmark_interfaces::srv::Echo;
using Run = r2r_benchmark_interfaces::action::Run;
using Message = std_msgs::msg::String;
#endif
using namespace std::chrono_literals;
static volatile std::sig_atomic_t stopping = 0;
static void stop_signal(int) { stopping = 1; }
static void require(bool condition, const std::string &message) {
  if (!condition)
    throw std::runtime_error(message);
}

struct Options {
  std::string backend, role, scenario, prefix, endpoint, ready, out,
      host_encoding, stop_marker, topic_congestion;
  size_t bytes = 256, samples = 300, warmup = 30, window = 1, threads = 1;
  int peer_pid = 0;
  explicit Options(int argc, char **argv) {
    std::map<std::string, std::string> values;
    for (int i = 1; i < argc; i += 2) {
      require(i + 1 < argc, "Expected --option value");
      require(values.emplace(argv[i], argv[i + 1]).second,
              "Duplicate argument");
    }
    const std::set<std::string> known = {
        "--backend", "--role",    "--case",     "--prefix",       "--endpoint",
        "--ready",   "--out",     "--bytes",    "--samples",      "--warmup",
        "--window",  "--threads", "--peer-pid", "--host-encoding", "--stop-marker", "--topic-congestion"};
    for (const auto &value : values)
      require(known.count(value.first), "Unknown option: " + value.first);
    auto get = [&](const char *key, const std::string &fallback = "") {
      auto it = values.find(key);
      return it == values.end() ? fallback : it->second;
    };
    auto number = [&](const char *key, size_t fallback) {
      const auto text = get(key, std::to_string(fallback));
      size_t end;
      require(!text.empty() && text[0] != '-', "Invalid nonnegative integer");
      auto value = std::stoull(text, &end);
      require(end == text.size(), "Invalid integer");
      return size_t(value);
    };
    backend = get("--backend");
    role = get("--role");
    scenario = get("--case");
    prefix = get("--prefix");
    endpoint = get("--endpoint");
    ready = get("--ready");
    out = get("--out");
    host_encoding = get("--host-encoding", "auto");
    stop_marker = get("--stop-marker");
    topic_congestion = get("--topic-congestion", "block");
    require(topic_congestion == "block" || topic_congestion == "drop", "Invalid topic congestion policy");
    require(host_encoding == "auto" || host_encoding == "json",
            "host encoding must be auto or json");
    bytes = number("--bytes", bytes);
    samples = number("--samples", samples);
    warmup = number("--warmup", warmup);
    window = number("--window", window);
    threads = number("--threads", threads);
    peer_pid = number("--peer-pid", 0);
    require(backend == "ros" || backend == "r2r", "backend must be ros or r2r");
    require(role == "server" || role == "client",
            "role must be server or client");
    require(scenario == "topic" || scenario == "service" ||
                scenario == "action_short" || scenario == "action_feedback" ||
                scenario == "action_cancel",
            "Unknown case");
    require(bytes >= 16 && bytes <= 1048576 && samples >= 1 &&
                samples <= 1000000 && warmup <= 1000000 && window >= 1 &&
                window <= 8 && threads >= 1 && threads <= 8,
            "Argument outside benchmark limits");
    require(!prefix.empty() && prefix.find_first_not_of(
                                   "abcdefghijklmnopqrstuvwxyz0123456789_") ==
                                   std::string::npos,
            "Invalid unique prefix");
    require(backend != "r2r" || !endpoint.empty(), "R2R requires endpoint");
  }
};

static std::string payload(uint64_t sequence, size_t size) {
  std::ostringstream stream;
  stream << std::hex << std::setw(16) << std::setfill('0') << sequence;
  auto text = stream.str();
  text.append(size - text.size(), 'x');
  return text;
}
static uint64_t validate(const std::string &data, size_t size) {
  require(data.size() == size, "Payload size mismatch");
  require(data.find_first_not_of("0123456789abcdef", 0) > 15,
          "Invalid sequence encoding");
  require(data.find_first_not_of('x', 16) == std::string::npos,
          "Full payload content mismatch");
  return std::stoull(data.substr(0, 16), nullptr, 16);
}
static void ready(const Options &options) {
  require(!options.ready.empty(), "Server requires readiness path");
  std::ofstream file(options.ready);
  file << "ready\n";
  file.close();
  require(bool(file), "Cannot write readiness marker");
}

#ifndef R2R_BENCHMARK_WORKER
class WorkPool {
  std::mutex mutex_;
  std::condition_variable changed_;
  bool stopped_ = false;
  std::deque<std::function<void()>> queue_;
  std::vector<std::thread> threads_;

public:
  explicit WorkPool(size_t workers) {
    for (size_t i = 0; i < workers; ++i)
      threads_.emplace_back([this] {
        for (;;) {
          std::function<void()> work;
          {
            std::unique_lock<std::mutex> lock(mutex_);
            changed_.wait(lock, [&] { return stopped_ || !queue_.empty(); });
            if (stopped_ && queue_.empty())
              return;
            work = std::move(queue_.front());
            queue_.pop_front();
          }
          work();
        }
      });
  }
  ~WorkPool() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stopped_ = true;
    }
    changed_.notify_all();
    for (auto &thread : threads_)
      thread.join();
  }
  void submit(std::function<void()> work) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      require(queue_.size() < 32, "Action work queue overflow");
      queue_.push_back(std::move(work));
    }
    changed_.notify_one();
  }
};

class RosLoop {
public:
  rclcpp::Node::SharedPtr node;
  rclcpp::CallbackGroup::SharedPtr group;

private:
  std::unique_ptr<rclcpp::Executor> executor_;
  std::thread spin_;

public:
  explicit RosLoop(const Options &options) {
    rclcpp::init(0, nullptr, rclcpp::InitOptions(),
                 rclcpp::SignalHandlerOptions::None);
    node = std::make_shared<rclcpp::Node>("cpp_" + options.prefix + "_" +
                                          options.role);
    group = node->create_callback_group(rclcpp::CallbackGroupType::Reentrant);
    if (options.threads == 1)
      executor_ = std::make_unique<rclcpp::executors::SingleThreadedExecutor>();
    else
      executor_ = std::make_unique<rclcpp::executors::MultiThreadedExecutor>(
          rclcpp::ExecutorOptions(), options.threads);
    executor_->add_node(node);
    spin_ = std::thread([this] { executor_->spin(); });
  }
  void stop() {
    executor_->cancel();
    if (spin_.joinable())
      spin_.join();
  }
  ~RosLoop() {
    stop();
    rclcpp::shutdown();
  }
};

static void ros_server(const Options &options) {
  RosLoop loop(options);
  auto qos = rclcpp::QoS(10).reliable().durability_volatile();
  rclcpp::Publisher<Message>::SharedPtr publisher;
  rclcpp::Subscription<Message>::SharedPtr subscriber;
  rclcpp::Service<Echo>::SharedPtr service;
  rclcpp_action::Server<Run>::SharedPtr action;
  WorkPool pool(options.window);
  if (options.scenario == "topic") {
    publisher = loop.node->create_publisher<Message>(
        "/" + options.prefix + "/out", qos);
    rclcpp::SubscriptionOptions sub_options;
    sub_options.callback_group = loop.group;
    subscriber = loop.node->create_subscription<Message>(
        "/" + options.prefix + "/in", qos,
        [publisher](Message::UniquePtr message) {
          publisher->publish(std::move(message));
        },
        sub_options);
  } else if (options.scenario == "service") {
    service = loop.node->create_service<Echo>(
        "/" + options.prefix + "/echo",
        [](const Echo::Request::SharedPtr request,
           Echo::Response::SharedPtr response) {
          response->sequence = request->sequence;
          response->data = request->data;
        },
        rmw_qos_profile_services_default, loop.group);
  } else {
    using GoalHandle = rclcpp_action::ServerGoalHandle<Run>;
    action = rclcpp_action::create_server<Run>(
        loop.node, "/" + options.prefix + "/run",
        [](const rclcpp_action::GoalUUID &, std::shared_ptr<const Run::Goal>) {
          return rclcpp_action::GoalResponse::ACCEPT_AND_EXECUTE;
        },
        [](std::shared_ptr<GoalHandle>) {
          return rclcpp_action::CancelResponse::ACCEPT;
        },
        [&pool](std::shared_ptr<GoalHandle> goal) {
          pool.submit([goal] {
            const auto request = goal->get_goal();
            uint32_t count = 0;
            auto feedback = [&] {
              auto update = std::make_shared<Run::Feedback>();
              update->sequence = request->sequence;
              update->progress = ++count;
              goal->publish_feedback(update);
            };
            auto result = std::make_shared<Run::Result>();
            result->sequence = request->sequence;
            if (request->until_cancel) {
              std::this_thread::sleep_for(5ms);
              feedback();
              const auto deadline = Clock::now() + 10s;
              while (!goal->is_canceling() && !stopping &&
                     Clock::now() < deadline)
                std::this_thread::sleep_for(1ms);
              result->feedback_count = count;
              if (goal->is_canceling())
                goal->canceled(result);
              else
                goal->abort(result);
            } else {
              for (uint32_t i = 0; i < request->feedback_count; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(
                    request->duration_ms /
                    std::max(1u, request->feedback_count)));
                feedback();
              }
              result->feedback_count = count;
              goal->succeed(result);
            }
          });
        },
        rcl_action_server_get_default_options(), loop.group);
  }
  ready(options);
  while (!stopping)
    std::this_thread::sleep_for(10ms);
  loop.stop();
}

#endif

static void r2r_server(const Options &options, const r2r::Context* external = nullptr) {
  auto host = external ? nullptr : std::make_unique<BenchmarkHost>(options.endpoint, true, options.host_encoding != "json");
  r2r::Context context = external ? *external : r2r::Context(&host->abi,
                       {{"session_id", options.prefix}, {"step_id", "server"}});
  auto running = [&] { return !stopping && (options.stop_marker.empty() || !std::filesystem::exists(options.stop_marker)); };
  std::atomic<bool> business_stopped{false};
  if (options.scenario == "topic") {
    context.advertise(options.prefix + "/out", options.topic_congestion);
    context.subscribe(options.prefix + "/in", "std_msgs/msg/String");
    ready(options);
    const bool diagnostics = std::getenv("R2R_BENCHMARK_DIAGNOSTICS") != nullptr;
    size_t received = 0, echoed = 0;
    uint64_t last_received = UINT64_MAX, last_echoed = UINT64_MAX;
    while (running())
      if (auto message = context.receive(options.prefix + "/in", 50)) {
        if (diagnostics) {
          last_received = validate(message->at("data").get_ref<const std::string &>(), options.bytes);
          ++received;
        }
        context.publish(options.prefix + "/out", *message,
                        "std_msgs/msg/String");
        if (diagnostics) { last_echoed = last_received; ++echoed; }
      }
    if (diagnostics)
      std::cerr << "TOPIC_SERVER " << Json{{"received", received}, {"echoed", echoed},
          {"last_received", last_received}, {"last_echoed", last_echoed},
          {"transport", context.topic_stats()}}.dump() << std::endl;
    return;
  }
  r2r::RosProvider provider(context, options.prefix, "", "", 32);
  if (options.scenario == "service")
    provider.service("echo", "r2r_benchmark_interfaces/srv/Echo",
                     [](const Json &request, r2r::RosInvocation &ctx) {
                       return ctx.result(request);
                     });
  else
    provider.action(
        "run", "r2r_benchmark_interfaces/action/Run",
        [](const Json &request, r2r::RosInvocation &ctx) -> r2r::RosOutcome {
          const auto sequence = request.at("sequence").get<uint64_t>();
          uint32_t count = 0;
          auto feedback = [&] {
            ctx.feedback({{"sequence", sequence}, {"progress", ++count}});
          };
          if (request.at("until_cancel").get<bool>()) {
            std::this_thread::sleep_for(5ms);
            feedback();
            const auto deadline = Clock::now() + 10s;
            while (!ctx.cancelled() && !stopping && Clock::now() < deadline)
              std::this_thread::sleep_for(1ms);
            if (ctx.cancelled())
              return ctx.canceled(
                  {{"sequence", sequence}, {"feedback_count", count}});
            return r2r::RosOutcome{
                "ABORTED",
                {{"sequence", sequence}, {"feedback_count", count}},
                "Cancel not received"};
          }
          const auto updates = request.at("feedback_count").get<uint32_t>();
          for (uint32_t i = 0; i < updates; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(
                request.at("duration_ms").get<uint32_t>() /
                std::max(1u, updates)));
            feedback();
          }
          return ctx.result(
              {{"sequence", sequence}, {"feedback_count", count}});
        });
  provider.start();
  std::vector<std::thread> workers;
  for (size_t i = 0; i < options.window; ++i)
    workers.emplace_back([&] {
      while (!business_stopped)
        provider.process_one(50);
    });
  ready(options);
  while (running())
    std::this_thread::sleep_for(10ms);
  business_stopped = true;
  for (auto &thread : workers)
    thread.join();
  provider.close();
}

class Client {
public:
  virtual ~Client() = default;
  virtual void send_topic(uint64_t) = 0;
  virtual uint64_t receive_topic() = 0;
  virtual void call(uint64_t) = 0;
  virtual Json details() const = 0;
};

class R2RClient final : public Client {
  const Options &options_;
  std::unique_ptr<BenchmarkHost> host_;
  r2r::Context context_;
  std::unique_ptr<r2r::RosBridgeClient> rpc_;

public:
  explicit R2RClient(const Options &options, const r2r::Context* external = nullptr)
      : options_(options),
        host_(external ? nullptr : std::make_unique<BenchmarkHost>(options.endpoint, false, options.host_encoding != "json")),
        context_(external ? *external : r2r::Context(&host_->abi,
                 {{"session_id", options.prefix}, {"step_id", "client"}})) {
    if (options.scenario == "topic") {
      context_.advertise(options.prefix + "/in", options.topic_congestion);
      context_.subscribe(options.prefix + "/out", "std_msgs/msg/String");
      // First echo proves both data subscriptions are operational. This
      // handshake is excluded from warmup and measured samples.
      auto end = Clock::now() + 15s;
      do {
        send_topic(UINT64_MAX);
        if (auto reply = context_.receive(options.prefix + "/out", 100)) {
          require(validate(reply->at("data").get_ref<const std::string &>(),
                           options.bytes) == UINT64_MAX,
                  "Readiness echo mismatch");
          return;
        }
      } while (Clock::now() < end);
      throw std::runtime_error("R2R data subscription readiness timeout");
    }
    rpc_ =
        std::make_unique<r2r::RosBridgeClient>(context_, options.prefix, 15000);
    rpc_->describe();
  }
  void send_topic(uint64_t sequence) override {
    context_.publish(options_.prefix + "/in",
                     {{"data", payload(sequence, options_.bytes)}},
                     "std_msgs/msg/String");
  }
  uint64_t receive_topic() override {
    auto message = context_.receive(options_.prefix + "/out", 15000);
    if (!message)
      throw std::runtime_error("R2R topic timeout; transport=" + context_.topic_stats().dump());
    return validate(message->at("data").get_ref<const std::string &>(),
                    options_.bytes);
  }
  void call(uint64_t sequence) override {
    if (options_.scenario == "service") {
      const auto result =
          rpc_->call_service("echo",
                             {{"sequence", sequence},
                              {"data", payload(sequence, options_.bytes)}})
              .result(15);
      require(result.at("sequence") == sequence &&
                  validate(result.at("data").get_ref<const std::string &>(), options_.bytes) == sequence,
              "Service response mismatch");
      return;
    }
    const bool feedback = options_.scenario == "action_feedback",
               cancel = options_.scenario == "action_cancel";
    auto goal = rpc_->send_goal("run", {{"sequence", sequence},
                                        {"duration_ms", feedback ? 12 : 0},
                                        {"feedback_count", feedback ? 3 : 0},
                                        {"until_cancel", cancel}});
    if (cancel) {
      const auto end = Clock::now() + 10s;
      while (goal.feedback().at("feedback").empty()) {
        require(Clock::now() < end, "Action did not start");
        std::this_thread::sleep_for(1ms);
      }
      require(goal.cancel().at("accepted").get<bool>(),
              "Cancellation rejected");
    }
    const auto state = goal.wait(15);
    require(state.at("state") == (cancel ? "CANCELED" : "SUCCEEDED"),
            "Action terminal state mismatch");
    require(state.at("result").at("sequence") == sequence,
            "Action result sequence mismatch");
    const auto expected = feedback ? 3u : cancel ? 1u : 0u;
    const auto updates =
        expected ? goal.feedback().at("feedback") : Json::array();
    require(updates.size() == expected, "Action feedback count mismatch");
    for (size_t i = 0; i < updates.size(); ++i)
      require(updates[i].at("data").at("sequence") == sequence &&
                  updates[i].at("data").at("progress") == i + 1,
              "Action feedback mismatch");
    require(state.at("result").at("feedback_count") == expected,
            "Action result feedback count mismatch");
  }
  Json details() const override {
    return {
        {"application_api", "R2R C++ Context / RosBridgeClient / RosProvider"},
        {"transport", options_.scenario=="topic"?"Zenoh TCP loopback":"negotiated local IPC / Zenoh TCP fallback"},
        {"rpc_transport", host_ ? host_->bridge.rpc_transport_stats() : Json("owned by Native Worker")},
        {"topic_encoding", options_.host_encoding == "json"
                               ? "SDK JSON ABI + typed R2RM/CDR"
                               : "SDK borrowed value ABI + typed R2RM/CDR"},
        {"rpc_encoding", options_.host_encoding=="json"?"JSON host ABI / JSON wire":"value host ABI / negotiated MessagePack wire"},
        {"ledger", "in memory; default bounded retention"}};
  }
};

#ifndef R2R_BENCHMARK_WORKER
class RosClient final : public Client {
  const Options &options_;
  RosLoop loop_;
  rclcpp::Publisher<Message>::SharedPtr publisher_;
  std::vector<rclcpp::Subscription<Message>::SharedPtr> subscriptions_;
  rclcpp::Client<Echo>::SharedPtr service_;
  rclcpp_action::Client<Run>::SharedPtr action_;
  std::mutex mutex_, goal_submission_mutex_;
  std::condition_variable changed_;
  std::deque<std::string> incoming_;
  template <class Future> static auto await(Future &&future) {
    require(future.wait_for(15s) == std::future_status::ready,
            "ROS operation timeout");
    return future.get();
  }

public:
  explicit RosClient(const Options &options)
      : options_(options), loop_(options) {
    const auto qos = rclcpp::QoS(10).reliable().durability_volatile();
    if (options.scenario == "topic") {
      publisher_ = loop_.node->create_publisher<Message>(
          "/" + options.prefix + "/in", qos);
      rclcpp::SubscriptionOptions sub_options;
      sub_options.callback_group = loop_.group;
      subscriptions_.push_back(loop_.node->create_subscription<Message>(
          "/" + options.prefix + "/out", qos,
          [this](Message::UniquePtr message) {
            {
              std::lock_guard<std::mutex> lock(mutex_);
              incoming_.push_back(std::move(message->data));
            }
            changed_.notify_one();
          },
          sub_options));
      const auto deadline = Clock::now() + 15s;
      while (publisher_->get_subscription_count() < 1 ||
             subscriptions_.front()->get_publisher_count() < 1) {
        require(Clock::now() < deadline, "ROS topic discovery timeout");
        std::this_thread::sleep_for(10ms);
      }
    } else if (options.scenario == "service") {
      service_ = loop_.node->create_client<Echo>(
          "/" + options.prefix + "/echo", rmw_qos_profile_services_default,
          loop_.group);
      require(service_->wait_for_service(15s), "ROS service unavailable");
    } else {
      action_ = rclcpp_action::create_client<Run>(
          loop_.node, "/" + options.prefix + "/run", loop_.group);
      require(action_->wait_for_action_server(15s), "ROS action unavailable");
    }
  }
  ~RosClient() override { loop_.stop(); }
  void send_topic(uint64_t sequence) override {
    auto message = std::make_unique<Message>();
    message->data = payload(sequence, options_.bytes);
    publisher_->publish(std::move(message));
  }
  uint64_t receive_topic() override {
    std::string data;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      require(changed_.wait_for(lock, 15s, [&] { return !incoming_.empty(); }),
              "ROS topic timeout");
      data = std::move(incoming_.front());
      incoming_.pop_front();
    }
    return validate(data, options_.bytes);
  }
  void call(uint64_t sequence) override {
    if (options_.scenario == "service") {
      auto request = std::make_shared<Echo::Request>();
      request->sequence = sequence;
      request->data = payload(sequence, options_.bytes);
      const auto result = await(service_->async_send_request(request));
      require(result->sequence == sequence &&
                  validate(result->data, options_.bytes) == sequence,
              "ROS service response mismatch");
      return;
    }
    const bool feedback = options_.scenario == "action_feedback",
               cancel = options_.scenario == "action_cancel";
    Run::Goal request;
    request.sequence = sequence;
    request.duration_ms = feedback ? 12 : 0;
    request.feedback_count = feedback ? 3 : 0;
    request.until_cancel = cancel;
    struct Updates {
      std::mutex mutex;
      std::condition_variable changed;
      std::vector<Run::Feedback> values;
    };
    auto updates = std::make_shared<Updates>();
    rclcpp_action::Client<Run>::SendGoalOptions goal_options;
    goal_options.feedback_callback =
        [updates](auto, std::shared_ptr<const Run::Feedback> item) {
          {
            std::lock_guard<std::mutex> lock(updates->mutex);
            updates->values.push_back(*item);
          }
          updates->changed.notify_all();
        };
    // Humble's goal UUID generator has per-client mutable state. Serialize
    // submission only; goal execution and result waits remain concurrent.
    const auto submitted = [&] {
      std::lock_guard<std::mutex> lock(goal_submission_mutex_);
      return action_->async_send_goal(request, goal_options);
    }();
    auto goal = await(submitted);
    require(bool(goal), "ROS goal rejected");
    auto future = action_->async_get_result(goal);
    if (cancel) {
      {
        std::unique_lock<std::mutex> lock(updates->mutex);
        require(updates->changed.wait_for(
                    lock, 10s, [&] { return !updates->values.empty(); }),
                "ROS action did not start");
      }
      auto response = await(action_->async_cancel_goal(goal));
      require(!response->goals_canceling.empty(), "ROS cancellation rejected");
    }
    const auto result = await(future);
    require(result.code == (cancel ? rclcpp_action::ResultCode::CANCELED
                                   : rclcpp_action::ResultCode::SUCCEEDED),
            "ROS Action terminal mismatch");
    const auto expected = feedback ? 3u : cancel ? 1u : 0u;
    require(result.result->sequence == sequence &&
                result.result->feedback_count == expected,
            "ROS Action result mismatch");
    std::unique_lock<std::mutex> lock(updates->mutex);
    require(updates->changed.wait_for(
                lock, 2s, [&] { return updates->values.size() >= expected; }),
            "ROS feedback missing");
    require(updates->values.size() == expected, "ROS feedback count mismatch");
    for (size_t i = 0; i < updates->values.size(); ++i)
      require(updates->values[i].sequence == sequence &&
                  updates->values[i].progress == i + 1,
              "ROS feedback content mismatch");
  }
  Json details() const override {
    return {{"application_api", "ROS 2 rclcpp / rclcpp_action"},
            {"rmw", rmw_get_implementation_identifier()},
            {"topic_encoding", "typed std_msgs/msg/String CDR"},
            {"topic_qos", "reliable/volatile/keep_last(10)"}};
  }
};

#endif

struct Resources {
  double cpu_s = 0;
  size_t rss_bytes = 0;
};
static Resources resources(int pid) {
  std::ifstream stat("/proc/" + std::to_string(pid) + "/stat");
  std::string line;
  std::getline(stat, line);
  require(!line.empty(), "Peer process disappeared");
  std::istringstream fields(line.substr(line.rfind(')') + 2));
  std::vector<std::string> values;
  std::string field;
  while (fields >> field)
    values.push_back(field);
  require(values.size() > 21, "Invalid process statistics");
  return {(std::stod(values[11]) + std::stod(values[12])) /
              sysconf(_SC_CLK_TCK),
          std::stoull(values[21]) * size_t(sysconf(_SC_PAGESIZE))};
}
static Resources total_resources(int peer) {
  auto value = resources(getpid());
  if (peer) {
    auto other = resources(peer);
    value.cpu_s += other.cpu_s;
    value.rss_bytes += other.rss_bytes;
  }
  return value;
}

static Json measure(Client &client, const Options &options) {
  std::vector<double> latencies(options.samples);
  std::vector<Json> events(options.samples);
  auto topic = [&](size_t count, uint64_t base, bool measured) {
    std::map<uint64_t, Clock::time_point> pending;
    size_t sent = 0, completed = 0;
    auto send = [&] {
      const auto sequence = base + sent++;
      pending.emplace(sequence, Clock::now());
      client.send_topic(sequence);
    };
    while (sent < std::min(count, options.window))
      send();
    while (completed < count) {
      uint64_t sequence;
      try { sequence = client.receive_topic(); }
      catch (const std::exception& error) {
        Json outstanding = Json::array();
        for (const auto& item : pending) outstanding.push_back(item.first);
        throw std::runtime_error(std::string(error.what()) + "; pending=" + outstanding.dump() +
                                 "; sent=" + std::to_string(sent) + "; completed=" + std::to_string(completed));
      }
      const auto found = pending.find(sequence);
      require(found != pending.end(),
              "Duplicate, unexpected or stale Topic response");
      const auto elapsed = std::chrono::duration<double, std::micro>(
                               Clock::now() - found->second)
                               .count();
      pending.erase(found);
      if (measured) {
        const auto index = sequence - base;
        latencies.at(index) = elapsed;
        events.at(index) = {{"sequence", sequence}, {"rtt_us", elapsed}};
      }
      ++completed;
      if (sent < count)
        send();
    }
  };
  for (size_t i = 0; i < options.warmup; ++i) {
    if (options.scenario == "topic") {
      client.send_topic(i);
      require(client.receive_topic() == i, "Warmup Topic mismatch");
    } else
      client.call(i);
  }
  const auto before = total_resources(options.peer_pid);
  const auto begin = Clock::now();
  if (options.scenario == "topic")
    topic(options.samples, options.warmup, true);
  else {
    std::atomic<size_t> next{0};
    std::vector<std::future<void>> workers;
    for (size_t i = 0; i < options.window; ++i)
      workers.push_back(std::async(std::launch::async, [&] {
        for (;;) {
          const auto index = next.fetch_add(1);
          if (index >= options.samples)
            return;
          const auto sequence = options.warmup + index;
          const auto start = Clock::now();
          client.call(sequence);
          const auto elapsed =
              std::chrono::duration<double, std::micro>(Clock::now() - start)
                  .count();
          latencies[index] = elapsed;
          events[index] = {{"sequence", sequence}, {"rtt_us", elapsed}};
        }
      }));
    for (auto &worker : workers)
      worker.get();
  }
  const auto elapsed =
      std::chrono::duration<double>(Clock::now() - begin).count();
  const auto after = total_resources(options.peer_pid);
  auto sorted = latencies;
  std::sort(sorted.begin(), sorted.end());
  auto quantile = [&](double q) {
    return sorted.at(size_t((sorted.size() - 1) * q));
  };
  Json result = {
      {"backend", options.backend},
      {"language", "cpp"},
      {"host_encoding",
       options.backend == "r2r" ? options.host_encoding : "n/a"},
      {"topic_congestion", options.backend == "r2r" && options.scenario == "topic" ? options.topic_congestion : "n/a"},
      {"case", options.scenario},
      {"payload_bytes",
       options.scenario.rfind("action", 0) == 0 ? 0 : options.bytes},
      {"samples", options.samples},
      {"warmup", options.warmup},
      {"window", options.window},
      {"executor_threads", options.threads},
      {"business_workers", options.window},
      {"p50_us", quantile(.5)},
      {"p95_us", quantile(.95)},
      {"p99_us", quantile(.99)},
      {"min_us", sorted.front()},
      {"max_us", sorted.back()},
      {"mean_us",
       std::accumulate(sorted.begin(), sorted.end(), 0.0) / sorted.size()},
      {"completions_per_s", options.samples / elapsed},
      {"elapsed_s", elapsed},
      {"aggregate_cpu_core_percent",
       (after.cpu_s - before.cpu_s) / elapsed * 100},
      {"aggregate_rss_before_mib", before.rss_bytes / 1048576.0},
      {"aggregate_rss_after_mib", after.rss_bytes / 1048576.0},
      {"failures", 0},
      {"events", events},
      {"path", client.details()},
      {"semantics",
       {{"latency", "application-confirmed full RTT; payload construction and "
                    "complete validation included"},
        {"topic_qos_equivalent", false},
        {"action_feedback", "12ms work, 3 validated updates"},
        {"action_cancel", "5ms startup work; wait for first feedback, cancel, "
                          "require CANCELED terminal"},
        {"security", false},
        {"disk_persistence", false},
        {"daemon_task_dispatch", false}}}};
  if (options.scenario == "topic" || options.scenario == "service")
    result["confirmed_payload_mib_s"] =
        options.samples * double(options.bytes) / elapsed / 1048576;
  return result;
}

#ifdef R2R_BENCHMARK_WORKER
struct CommunicationPrimitive : r2r::Primitive {
  r2r::Json execute(r2r::Context& context) override {
    std::vector<std::string> arguments{"worker"};
    for (auto it=context.params.begin(); it!=context.params.end(); ++it) {
      if (it.key().rfind("--",0)!=0) continue;
      arguments.push_back(it.key());
      arguments.push_back(it.value().is_string() ? it.value().get<std::string>() : it.value().dump());
    }
    std::vector<char*> argv;
    for (auto& argument:arguments) argv.push_back(argument.data());
    Options options(static_cast<int>(argv.size()),argv.data());
    if (options.role=="server") r2r_server(options,&context);
    else {
      R2RClient client(options,&context);
      auto row=measure(client,options);
      row["semantics"]["worker_process"]=true;
      row["semantics"]["daemon_task_dispatch"]=false;
      std::ofstream output(options.out);output<<row.dump(2)<<'\n';output.close();
      require(bool(output),"Cannot write Worker benchmark result");
    }
    return {{"success",true}};
  }
};
R2R_EXPORT_PRIMITIVE(CommunicationPrimitive)
#else

int main(int argc, char **argv) {
  try {
    Options options(argc, argv);
    std::signal(SIGTERM, stop_signal);
    std::signal(SIGINT, stop_signal);
    spdlog::set_level(spdlog::level::warn);
    if (options.role == "server") {
      if (options.backend == "ros")
        ros_server(options);
      else
        r2r_server(options);
      return 0;
    }
    std::unique_ptr<Client> client;
    if (options.backend == "ros")
      client = std::make_unique<RosClient>(options);
    else
      client = std::make_unique<R2RClient>(options);
    const auto result = measure(*client, options);
    require(!options.out.empty(), "Client requires output path");
    std::ofstream file(options.out);
    file << result.dump(2) << '\n';
    file.close();
    require(bool(file), "Cannot write benchmark output");
    std::cout << Json({{"case", options.scenario},
                       {"backend", options.backend},
                       {"host_encoding", options.backend == "r2r"
                                             ? options.host_encoding
                                             : "n/a"},
                       {"p50_us", result.at("p50_us")},
                       {"completions_per_s", result.at("completions_per_s")}})
                     .dump()
              << std::endl;
    return 0;
  } catch (const std::exception &error) {
    std::cerr << "Benchmark failed: " << error.what() << std::endl;
    return 1;
  }
}

#endif
