#pragma once

#include "r2r/types.hpp"
#include "r2r/core/r2r_context.hpp"
#include "r2r/core/primitives.hpp"
#include "r2r/collab/collaboration_manager.hpp"
#include "r2r.grpc.pb.h"

#include <grpcpp/grpcpp.h>
#include <spdlog/spdlog.h>
#include <memory>
#include <string>
#include <vector>
#include <optional>
#include <functional>
#include <fstream>
#include <sstream>
#include <mutex>
#include <map>
#include <ctime>

namespace r2r::transport {

using PrimitiveHandler = std::function<r2r::core::ExecutionResult(
    const std::string& prim,
    const std::string& params,
    const std::string& requester_uid,
    const std::vector<r2r::Blob>& input_blobs
)>;

using BidHandler = std::function<r2r::collab::BidResult(const r2r::collab::TaskRequest& req, const std::string& requester_uid)>;

using ManifestHandler = std::function<std::string()>;

// [New] plans to distribute : (session_id, scheduler_uid, task_units) back.
using PlanHandler = std::function<bool(
    const std::string& session_id,
    const std::string& scheduler_uid,
    const std::vector<r2r::proto::DistributedTaskUnit>& units
)>;

// Auxiliary Functions
static std::string read_file(const std::string& path) {
    std::ifstream t(path);
    if (!t.is_open()) return "";
    std::stringstream buffer; buffer << t.rdbuf(); return buffer.str();
}

// =============================================================================
// gRPC Service Implementation
// =============================================================================
class R2RServiceImpl final : public r2r::proto::R2RService::Service {
public:
    R2RServiceImpl(r2r::core::R2RContext& ctx, PrimitiveHandler ph, BidHandler bh, ManifestHandler mh, PlanHandler plh)
        : context_(ctx), prim_handler_(ph), bid_handler_(bh), manifest_handler_(mh), plan_handler_(plh) {}

    grpc::Status Login(grpc::ServerContext* context, const r2r::proto::LoginRequest* req, r2r::proto::LoginResponse* res) override {
        auto token_opt = context_.auth().login(req->uuid(), req->timestamp(), req->signature());
        if (token_opt) {
            res->set_success(true);
            res->set_token(token_opt.value());
            res->set_expiry(std::time(nullptr) + 3600);
        } else {
            res->set_success(false);
            return grpc::Status(grpc::StatusCode::UNAUTHENTICATED, "Invalid Auth");
        }
        return grpc::Status::OK;
    }

    grpc::Status InvokePrimitive(grpc::ServerContext* ctx,
                                 const r2r::proto::PrimitiveRequest* req,
                                 r2r::proto::PrimitiveResponse* res) override {
        auto client_metadata = ctx->client_metadata();
        auto iter = client_metadata.find("x-r2r-token");
        std::string token = (iter != client_metadata.end()) ? std::string(iter->second.data(), iter->second.length()) : "";

        std::string verified_uid;
        if (!context_.auth().verify_token(token, verified_uid)) {
            return grpc::Status(grpc::StatusCode::UNAUTHENTICATED, "Invalid Token");
        }
        // Allow yourself to move, or Scheduler to switch
        if (verified_uid != req->requester_uid() && req->requester_uid() != context_.manifest().uuid) {
             // Simple release and a more stringent production environment
        }

        if (prim_handler_) {
            try {
                std::vector<r2r::Blob> input_blobs;
                for (const auto& pb_blob : req->blobs()) {
                    r2r::Blob b;
                    b.data.assign(pb_blob.data().begin(), pb_blob.data().end());
                    b.mime_type = pb_blob.mime_type();
                    b.timestamp_us = pb_blob.timestamp_us();
                    for(auto s : pb_blob.shape()) b.shape.push_back(s);
                    input_blobs.push_back(std::move(b));
                }

                auto result = prim_handler_(req->primitive_name(), req->params_json(), req->requester_uid(), input_blobs);

                res->set_success(result.success);
                res->set_message(result.message);
                res->set_result_json(result.data.dump());

                for (const auto& blob : result.blobs) {
                    auto* pb_blob = res->add_blobs();
                    pb_blob->set_data(blob.data.data(), blob.data.size());
                    pb_blob->set_mime_type(blob.mime_type);
                    pb_blob->set_timestamp_us(blob.timestamp_us);
                    for(auto s : blob.shape) pb_blob->add_shape(s);
                }
            } catch (const std::exception& e) {
                res->set_success(false);
                res->set_message(e.what());
            }
        }
        return grpc::Status::OK;
    }

    grpc::Status RequestBid(grpc::ServerContext* context, const r2r::proto::BidRequest* req, r2r::proto::BidResponse* res) override {
        r2r::collab::TaskRequest task;
        task.task_id = req->task_id();
        task.model_selector = req->model_selector();
        task.estimated_flops = req->estimated_flops();
        task.energy_cost_joule = req->energy_cost_joule();
        task.max_latency_ms = req->max_latency_ms();
        task.ttl = req->ttl();
        task.original_requester_uid = req->original_requester_uid();
        for(const auto& tag : req->semantic_tags()) task.semantic_tags.push_back(tag);
        for(const auto& [k,v]: req->requirements()) task.requirements[k] = v;

        if (bid_handler_) {
            auto result = bid_handler_(task, "unknown");
            res->set_score(result.score);
            res->set_proposed_impl(result.proposed_impl);
            res->set_proposed_profile(result.proposed_profile);
        } else {
            res->set_score(0.0);
        }
        return grpc::Status::OK;
    }

    grpc::Status ExchangeManifest(grpc::ServerContext* context, const r2r::proto::ManifestData* req, r2r::proto::ManifestData* res) override {
        if (manifest_handler_) res->set_manifest_yaml(manifest_handler_());
        return grpc::Status::OK;
    }

    // [New] distribution interface achieved
    grpc::Status DispatchPlan(grpc::ServerContext* context, const r2r::proto::DispatchPlanRequest* req, r2r::proto::DispatchPlanResponse* res) override {
        if (plan_handler_) {
            std::vector<r2r::proto::DistributedTaskUnit> units;
            for(const auto& u : req->units()) units.push_back(u);

            bool accepted = plan_handler_(req->session_id(), req->scheduler_uid(), units);
            res->set_accepted(accepted);
            res->set_message(accepted ? "Plan Accepted" : "Plan Rejected");
        } else {
            res->set_accepted(false);
            res->set_message("No Plan Handler Registered");
        }
        return grpc::Status::OK;
    }

private:
    r2r::core::R2RContext& context_;
    PrimitiveHandler prim_handler_;
    BidHandler bid_handler_;
    ManifestHandler manifest_handler_;
    PlanHandler plan_handler_; // [New]
};

// =============================================================================
// Transport Client & Server Manager
// =============================================================================
class GrpcTransport {
public:
    GrpcTransport(r2r::core::R2RContext& ctx, const std::string& bind_addr,
                  PrimitiveHandler ph, BidHandler bh, ManifestHandler mh, PlanHandler plh)
        : context_(ctx) {
        service_ = std::make_unique<R2RServiceImpl>(ctx, ph, bh, mh, plh);

        std::string ca_pem = read_file(ctx.config().ca_cert_path);
        std::string key_pem = read_file(ctx.config().node_key_path);
        std::string cert_pem = read_file(ctx.config().node_cert_path);

        grpc::ServerBuilder builder;
        if (ca_pem.empty() || key_pem.empty() || cert_pem.empty()) {
            builder.AddListeningPort(bind_addr, grpc::InsecureServerCredentials());
        } else {
            grpc::SslServerCredentialsOptions ssl_opts;
            ssl_opts.pem_root_certs = ca_pem;
            ssl_opts.pem_key_cert_pairs.push_back({key_pem, cert_pem});
            ssl_opts.client_certificate_request = GRPC_SSL_REQUEST_AND_REQUIRE_CLIENT_CERTIFICATE_AND_VERIFY;
            builder.AddListeningPort(bind_addr, grpc::SslServerCredentials(ssl_opts));
        }
        builder.RegisterService(service_.get());
        server_ = builder.BuildAndStart();
    }

    ~GrpcTransport() { if(server_) server_->Shutdown(); }

    // [New] Distribution schedule client
    bool dispatch_plan(const std::string& ip, int port,
                       const std::string& session_id,
                       const std::string& scheduler_uid,
                       const std::vector<r2r::proto::DistributedTaskUnit>& units) {
        auto stub = create_stub(ip, port);
        if (!stub) return false;

        r2r::proto::DispatchPlanRequest req;
        req.set_session_id(session_id);
        req.set_scheduler_uid(scheduler_uid);
        for(const auto& u : units) {
            auto* p = req.add_units();
            *p = u;
        }

        r2r::proto::DispatchPlanResponse res;
        grpc::ClientContext ctx;
        ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::milliseconds(500)); // Quick distribution

        if (stub->DispatchPlan(&ctx, req, &res).ok()) {
            return res.accepted();
        }
        return false;
    }

    r2r::core::ExecutionResult call_remote_primitive(const std::string& ip, int port,
                                                     const std::string& prim, const std::string& params,
                                                     const std::string& requester_uid,
                                                     const std::vector<r2r::Blob>& input_blobs = {}) {
        std::string target = ip + ":" + std::to_string(port);
        std::string token = get_token(target);
        if (token.empty()) {
            if (!perform_login(target, ip, port)) return r2r::core::ExecutionResult::error("Login failed");
            token = get_token(target);
        }

        auto res = do_invoke(target, token, prim, params, requester_uid, input_blobs);
        if (res.success) return res;

        if (res.message == "AUTH_ERROR") {
            if (perform_login(target, ip, port)) {
                token = get_token(target);
                return do_invoke(target, token, prim, params, requester_uid, input_blobs);
            }
        }
        return res;
    }

    std::optional<r2r::collab::BidResult> request_bid(const std::string& ip, int port, const r2r::collab::TaskRequest& task) {
        auto stub = create_stub(ip, port);
        if (!stub) return std::nullopt;

        r2r::proto::BidRequest req;
        req.set_task_id(task.task_id);
        req.set_model_selector(task.model_selector);
        req.set_estimated_flops(task.estimated_flops);
        req.set_energy_cost_joule(task.energy_cost_joule);
        req.set_max_latency_ms(task.max_latency_ms);
        req.set_ttl(task.ttl);
        req.set_original_requester_uid(task.original_requester_uid);
        for(const auto& tag : task.semantic_tags) req.add_semantic_tags(tag);
        for(const auto& [k,v]: task.requirements) (*req.mutable_requirements())[k] = v;

        r2r::proto::BidResponse res;
        grpc::ClientContext ctx;
        ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::milliseconds(500));

        if (stub->RequestBid(&ctx, req, &res).ok()) {
            r2r::collab::BidResult result;
            result.score = res.score();
            result.proposed_impl = res.proposed_impl();
            result.proposed_profile = res.proposed_profile();
            return result;
        }
        return std::nullopt;
    }

    std::optional<std::string> exchange_manifest(const std::string& ip, int port, const std::string& my_uuid, const std::string& my_yaml) {
        auto stub = create_stub(ip, port);
        if (!stub) return std::nullopt;
        r2r::proto::ManifestData req; req.set_uuid(my_uuid); req.set_manifest_yaml(my_yaml);
        r2r::proto::ManifestData res;
        grpc::ClientContext ctx; ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(2));
        if (stub->ExchangeManifest(&ctx, req, &res).ok()) return res.manifest_yaml();
        return std::nullopt;
    }

private:
    std::unique_ptr<r2r::proto::R2RService::Stub> create_stub(const std::string& ip, int port) {
        std::string target = ip + ":" + std::to_string(port);
        std::string ca_pem = read_file(context_.config().ca_cert_path);
        std::string key_pem = read_file(context_.config().node_key_path);
        std::string cert_pem = read_file(context_.config().node_cert_path);

        grpc::ChannelArguments args;
        args.SetSslTargetNameOverride("localhost");

        if (ca_pem.empty()) {
            return r2r::proto::R2RService::NewStub(grpc::CreateCustomChannel(target, grpc::InsecureChannelCredentials(), args));
        }

        grpc::SslCredentialsOptions ssl_opts;
        ssl_opts.pem_root_certs = ca_pem;
        ssl_opts.pem_private_key = key_pem;
        ssl_opts.pem_cert_chain = cert_pem;
        return r2r::proto::R2RService::NewStub(grpc::CreateCustomChannel(target, grpc::SslCredentials(ssl_opts), args));
    }

    r2r::core::ExecutionResult do_invoke(const std::string& target, const std::string& token,
                                         const std::string& prim, const std::string& params, const std::string& uid,
                                         const std::vector<r2r::Blob>& input_blobs) {
        auto stub = create_stub(target.substr(0, target.find(':')), std::stoi(target.substr(target.find(':')+1)));

        r2r::proto::PrimitiveRequest req;
        req.set_primitive_name(prim);
        req.set_params_json(params);
        req.set_requester_uid(uid);
        for (const auto& blob : input_blobs) {
            auto* pb_blob = req.add_blobs();
            pb_blob->set_data(blob.data.data(), blob.data.size());
            pb_blob->set_mime_type(blob.mime_type);
            pb_blob->set_timestamp_us(blob.timestamp_us);
            for(auto s : blob.shape) pb_blob->add_shape(s);
        }

        r2r::proto::PrimitiveResponse res;
        grpc::ClientContext ctx;
        ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(5));
        ctx.AddMetadata("x-r2r-token", token);

        grpc::Status status = stub->InvokePrimitive(&ctx, req, &res);

        if (status.error_code() == grpc::StatusCode::UNAUTHENTICATED) {
            clear_token(target);
            return r2r::core::ExecutionResult::error("AUTH_ERROR");
        }
        if (!status.ok()) {
            return r2r::core::ExecutionResult::error(status.error_message());
        }

        r2r::core::ExecutionResult exec_res;
        exec_res.success = res.success();
        exec_res.message = res.message();
        try { exec_res.data = nlohmann::json::parse(res.result_json()); } catch(...) {}

        for (const auto& pb_blob : res.blobs()) {
            r2r::Blob b;
            b.data.assign(pb_blob.data().begin(), pb_blob.data().end());
            b.mime_type = pb_blob.mime_type();
            b.timestamp_us = pb_blob.timestamp_us();
            for(auto s : pb_blob.shape()) b.shape.push_back(s);
            exec_res.blobs.push_back(std::move(b));
        }

        return exec_res;
    }

    bool perform_login(const std::string& target, const std::string& ip, int port) {
        auto stub = create_stub(ip, port);
        r2r::proto::LoginRequest req;
        req.set_uuid(context_.manifest().uuid);
        int64_t ts = std::time(nullptr);
        req.set_timestamp(ts);
        req.set_signature(context_.auth().compute_signature(context_.manifest().uuid, ts));

        r2r::proto::LoginResponse res;
        grpc::ClientContext ctx;
        ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(2));

        if (stub->Login(&ctx, req, &res).ok() && res.success()) {
            save_token(target, res.token());
            return true;
        }
        return false;
    }

    void save_token(const std::string& target, const std::string& token) {
        std::lock_guard<std::mutex> lock(token_mutex_); token_cache_[target] = token;
    }
    std::string get_token(const std::string& target) {
        std::lock_guard<std::mutex> lock(token_mutex_); if (token_cache_.count(target)) return token_cache_[target]; return "";
    }
    void clear_token(const std::string& target) {
        std::lock_guard<std::mutex> lock(token_mutex_); token_cache_.erase(target);
    }

    r2r::core::R2RContext& context_;
    std::unique_ptr<R2RServiceImpl> service_;
    std::unique_ptr<grpc::Server> server_;
    std::mutex token_mutex_;
    std::map<std::string, std::string> token_cache_;
};

} // namespace r2r::transport
