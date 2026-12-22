#include <pybind11/pybind11.h>
#include <pybind11/stl.h> 
#include <pybind11/functional.h>

#include "r2r/core/r2r_context.hpp"
#include "r2r/transport/transport_manager.hpp"
#include "r2r/collab/collaboration_manager.hpp"
#include "r2r/collab/task_scheduler.hpp"
#include "r2r/core/config_loader.hpp"
#include "r2r/collab/task_registry.hpp"
#include "r2r/hardware/resource_monitor.hpp"
#include "r2r/core/plugin_loader.hpp"
#include "r2r/core/primitives.hpp"
#include "r2r/collab/policies/stsa_policy.hpp"
#include "r2r/python/py_wrappers.hpp"
#include <spdlog/spdlog.h>
#include <sstream>
#include <thread>
#include <atomic>

namespace py = pybind11;
using namespace r2r;
using namespace r2r::core;
using namespace r2r::transport;
using namespace r2r::collab;
using namespace r2r::python;

class R2RNodeWrapper {
public:
    R2RNodeWrapper() {}

    bool init(const std::string& config_path) {
        try {
            auto cfg = RuntimeConfig::load(config_path);
            
            ContextConfig ctx_config;
            ctx_config.manifest_path = cfg.node.manifest_path;
            ctx_config.safety_config.min_battery_soc = cfg.collab.min_battery_soc;
            ctx_config.cluster_secret = cfg.security.cluster_secret;
            ctx_config.token_ttl = cfg.security.token_ttl_seconds;
            ctx_config.ca_cert_path = cfg.security.ca_cert_path;
            ctx_config.node_cert_path = cfg.security.node_cert_path;
            ctx_config.node_key_path = cfg.security.node_key_path;

            ctx_config.explicit_plugins = cfg.extensions.explicit_plugins;
            ctx_config.python_primitive_dir = cfg.extensions.python_primitive_dir;
            ctx_config.cpp_primitive_dir = cfg.extensions.cpp_primitive_dir;

            context_ = std::make_shared<R2RContext>(ctx_config);
            if (!context_->init()) return false;

            TransportConfig t_config = cfg.network.transport;
            t_config.interface_ip = cfg.network.interface_ip;

            // [Modify] Pass bidding_window_ms
            transport_ = std::make_shared<TransportManager>(
                t_config, cfg.collab.bidding_window_ms, 0, context_
            );
            
            transport_->set_silent_threshold(cfg.collab.silent_score_threshold);

            auto stsa = std::make_shared<StsaPolicy>();
            nlohmann::json pol_conf;
            pol_conf["weights"]["latency"] = cfg.collab.weights.alpha;
            pol_conf["weights"]["energy"] = cfg.collab.weights.beta;
            stsa->init(pol_conf);

            collab_ = std::make_shared<CollaborationManager>(*context_, stsa);
            collab_->set_local_info("127.0.0.1", 0);

            collab_->set_peer_lookup([this]() { 
                auto full = transport_->get_peers();
                std::vector<PeerNode> nodes;
                for(const auto& p : full) nodes.push_back({p.uuid, p.ip, p.grpc_port, p.groups, p.ready, p.starting, p.robot_vendor, p.robot_product, p.robot_name});
                return nodes;
            });

            collab_->set_bid_sender([this](const std::string& target_uuid, int, const TaskRequest& req) {
                return transport_->request_bid(target_uuid, req);
            });

            collab_->set_link_status_provider([this](const std::string& uid) -> std::optional<LinkState> {
                auto peers = transport_->get_peers();
                for (const auto& p : peers) if (p.uuid == uid) return p.link;
                return std::nullopt;
            });

            registry_ = std::make_shared<TaskRegistry>();
            registry_->load_sources(cfg.tasks.config_paths,true,{},true);

            scheduler_ = std::make_shared<TaskScheduler>(*context_, *collab_, transport_, registry_);

            bind_callbacks();
            start_monitor();

            return true;
        } catch (const std::exception& e) {
            spdlog::error("[Python] Init failed: {}", e.what());
            return false;
        }
    }

    void start() { if (transport_) transport_->start(); spdlog::info("[Python] Node started."); }
    void stop() { running_ = false; if (monitor_thread_.joinable()) monitor_thread_.join(); if (transport_) transport_->stop(); spdlog::info("[Python] Node stopped."); }
    void execute_task(const std::string& task_name) {
        if (scheduler_) { std::thread([this, task_name]() { scheduler_->execute_task(task_name); }).detach(); }
    }
    bool inject_task_json(const std::string& json_str) { if (registry_) return registry_->load_from_json_string(json_str); return false; }
    std::vector<std::string> list_tasks() {return registry_?registry_->list_tasks():std::vector<std::string>{};}
    bool load_tasks(const std::string& source) {return registry_ && registry_->load_config(source);}
    bool reload_tasks() {
        if(!registry_)return false;
        try {registry_->reload(registry_->snapshot().at("revision").get<uint64_t>());return true;}
        catch(const std::exception& e){spdlog::error("[Python] Reload tasks failed: {}",e.what());return false;}
    }
    py::dict get_status() {
        py::dict d;
        if (context_) {
            auto res = context_->get_resource_status();
            d["battery"] = res.battery_soc; d["battery_known"] = res.battery_soc_known(); d["uuid"] = context_->manifest().uuid;
        } return d;
    }

private:
    void bind_callbacks() {
        if (!transport_ || !scheduler_ || !collab_) return;
        transport_->set_rpc_handlers(
            [this](const std::string& prim, const std::string& args, const std::string& uid, const std::vector<r2r::Blob>& blobs) {
                ExecutionContext ctx(uid, "py_rpc"); return scheduler_->execute_local_blocking(prim, args, ctx, blobs);
            },
            [this](const TaskRequest& req, const std::string& uid) { return collab_->handle_bid_request(req, uid); },
            [this]() { std::stringstream ss; ss << context_->manifest().raw_node; return ss.str(); }
        );
        transport_->set_plan_handler([this](const std::string& sid, const std::string& sch, const std::vector<r2r::proto::DistributedTaskUnit>& units, const nlohmann::json& step_map) {
            return scheduler_->handle_dispatch(sid, sch, units, step_map);
        });
        transport_->set_signal_handler([this](const std::string& uuid, bool ok, const std::string& src) {
            scheduler_->handle_signal(uuid, ok, src);
        });
    }

    void start_monitor() {
        running_ = true;
        monitor_thread_ = std::thread([this]() {
            r2r::hardware::ResourceMonitor monitor;
            while (running_) {
                auto res = monitor.get_status();
                if (context_) context_->update_resource_status(res);
                if (context_) { SceneNode n; n.uuid = context_->manifest().uuid; context_->graph().update_local(n); }
                std::this_thread::sleep_for(std::chrono::seconds(1));
            }
        });
    }

    std::shared_ptr<R2RContext> context_;
    std::shared_ptr<TransportManager> transport_;
    std::shared_ptr<CollaborationManager> collab_;
    std::shared_ptr<TaskScheduler> scheduler_;
    std::shared_ptr<TaskRegistry> registry_;
    std::atomic<bool> running_{false};
    std::thread monitor_thread_;
};

PYBIND11_MODULE(r2r_py, m) {
    m.doc() = "R2R Protocol Python Bindings";
    py::class_<PyOutputStream, std::shared_ptr<PyOutputStream>>(m, "OutputStream")
        .def("write", &PyOutputStream::write)
        .def("close", &PyOutputStream::close);
    py::class_<PyInputStream, std::shared_ptr<PyInputStream>>(m, "InputStream")
        .def("read", &PyInputStream::read)
        .def("close", &PyInputStream::close);
    py::class_<PyPrimitiveContext>(m, "PrimitiveContext")
        .def("open_output", &PyPrimitiveContext::open_output)
        .def("open_input", &PyPrimitiveContext::open_input)
        .def("is_cancelled", &PyPrimitiveContext::is_cancelled);
    py::class_<R2RNodeWrapper>(m, "Node")
        .def(py::init<>())
        .def("init", &R2RNodeWrapper::init)
        .def("start", &R2RNodeWrapper::start)
        .def("stop", &R2RNodeWrapper::stop)
        .def("execute_task", &R2RNodeWrapper::execute_task)
        .def("inject_task_json", &R2RNodeWrapper::inject_task_json)
        .def("list_tasks", &R2RNodeWrapper::list_tasks)
        .def("load_tasks", &R2RNodeWrapper::load_tasks)
        .def("reload_tasks", &R2RNodeWrapper::reload_tasks)
        .def("get_status", &R2RNodeWrapper::get_status);
}