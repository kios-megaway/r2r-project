#include "r2r/scheduling/replica_runtime.hpp"
#include "r2r/core/scheduling_contract.hpp"
#include "r2r/scheduling/fast_router.hpp"
#include <algorithm>
#include <cmath>
#include <set>
#include <stdexcept>
#include <limits>
#include <filesystem>
#include <sqlite3.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace r2r::scheduling {
namespace {
using Statement=std::unique_ptr<sqlite3_stmt,decltype(&sqlite3_finalize)>;
Statement prepare(sqlite3* db,const char* sql) {
    sqlite3_stmt* raw=nullptr;
    if(sqlite3_prepare_v2(db,sql,-1,&raw,nullptr)!=SQLITE_OK)throw std::runtime_error(sqlite3_errmsg(db));
    return Statement(raw,sqlite3_finalize);
}
void text(sqlite3_stmt* stmt,int index,const std::string& value) {
    sqlite3_bind_text(stmt,index,value.c_str(),int(value.size()),SQLITE_TRANSIENT);
}
}
ReplicaRuntime::~ReplicaRuntime() {if(recovery_db_)sqlite3_close(recovery_db_);}
void ReplicaRuntime::set_recovery_directory(const std::string& directory) {
    std::lock_guard<std::mutex> lock(mutex_);
    if(directory.empty())return;
    std::filesystem::create_directories(directory);
    std::filesystem::permissions(directory,std::filesystem::perms::owner_all,std::filesystem::perm_options::replace);
    const auto path=std::filesystem::weakly_canonical(std::filesystem::path(directory)/"replicas.sqlite3").string();
    if(recovery_db_) {
        if(path==sqlite3_db_filename(recovery_db_,"main"))return;
        if(!pools_.empty())throw std::invalid_argument("Changing an active replica journal directory requires a daemon restart");
        sqlite3_close(recovery_db_);recovery_db_=nullptr;
    }
    const int file=::open(path.c_str(),O_CREAT|O_RDWR,0600);
    if(file<0)throw std::runtime_error("cannot create replica recovery database");
    const int secured=::fchmod(file,0600);::close(file);
    if(secured<0)throw std::runtime_error("cannot secure replica recovery database");
    if(sqlite3_open(path.c_str(),&recovery_db_)!=SQLITE_OK)throw std::runtime_error("cannot open replica recovery database");
    sqlite3_busy_timeout(recovery_db_,5000);
    if(sqlite3_exec(recovery_db_,"PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL; CREATE TABLE IF NOT EXISTS pools (session TEXT, service TEXT, checkpoint TEXT NOT NULL, PRIMARY KEY(session,service));",nullptr,nullptr,nullptr)!=SQLITE_OK)
        throw std::runtime_error("cannot initialize replica recovery database");
    auto rows=prepare(recovery_db_,"SELECT checkpoint FROM pools");
    int rc;
    while((rc=sqlite3_step(rows.get()))==SQLITE_ROW) {
        const auto saved=Json::parse(reinterpret_cast<const char*>(sqlite3_column_text(rows.get(),0)));
        const auto sid=saved.at("session").get<std::string>(),service=saved.at("service").get<std::string>();
        if(pools_.count({sid,service}))continue;
        auto p=std::make_shared<Pool>();p->session=sid;p->service=service;p->policy=saved.at("policy");
        p->recovery_context=saved.value("context",Json());p->serial=saved.at("serial");
        p->cursor=saved.at("cursor");p->snapshot_cursor=saved.at("snapshot_cursor");
        p->initial=saved.at("initial");p->log=saved.at("log");p->log_bytes=p->log.dump().size();
        p->state_bytes=saved.at("state_bytes");p->activate_after=Clock::now()+std::chrono::milliseconds(2200);
        for(const auto& row:saved.at("members")) {
            Member m;m.instance=row.at("instance");m.node_uid=row.at("node");m.stopped=row.at("stopped");
            m.retiring=row.at("retiring");m.draining=row.at("draining");m.cursor=row.at("cursor");
            m.requested_node=row.value("requested_node",std::string());
            m.seen=Clock::now()-std::chrono::seconds(10);p->members.emplace(row.at("id"),std::move(m));
        }
        for(const auto& row:saved.at("shards")) {
            Shard shard;shard.owner=row.at("owner");shard.state=row.at("state");shard.version=row.at("version");
            shard.epoch=row.at("epoch");shard.faulted=row.at("faulted").get<bool>() || row.at("busy").get<bool>();
            p->shards.emplace(row.at("key"),std::move(shard));
        }
        if(saved.contains("topology")) {
            const auto& t=saved.at("topology");p->stream_root=t.at("root");
            p->stream_topology=std::make_unique<StreamTopology>(p->stream_root);
            p->stream_generation=p->stream_pending_generation=t.at("generation");
            p->stream_topology->restore(p->stream_generation,t.at("aggregator"),t.at("target"),
                t.at("order").get<std::vector<std::string>>(),t.at("draining").get<std::vector<std::string>>());
            p->stream_retiring=t.at("retiring");p->stream_retire_generation=t.at("retire_generation");
        }
        p->saved_checkpoint=saved.dump();pools_[{sid,service}]=std::move(p);
    }
    if(rc!=SQLITE_DONE)throw std::runtime_error(sqlite3_errmsg(recovery_db_));
}
void ReplicaRuntime::persist_locked(const std::shared_ptr<Pool>& p) {
    if(!recovery_db_)return;
    Json saved={{"session",p->session},{"service",p->service},{"policy",p->policy},{"context",p->recovery_context},
        {"serial",p->serial},{"cursor",p->cursor},{"snapshot_cursor",p->snapshot_cursor},{"initial",p->initial},
        {"log",p->log},{"state_bytes",p->state_bytes},{"members",Json::array()},{"shards",Json::array()}};
    for(const auto& [id,m]:p->members)saved["members"].push_back({{"id",id},{"instance",m.instance},{"node",m.node_uid},
        {"stopped",m.stopped},{"retiring",m.retiring},{"draining",m.draining},{"cursor",m.cursor},{"requested_node",m.requested_node}});
    for(const auto& [key,s]:p->shards)saved["shards"].push_back({{"key",key},{"owner",s.owner},{"state",s.state},
        {"version",s.version},{"epoch",s.epoch},{"faulted",s.faulted},{"busy",s.busy}});
    if(p->stream_topology) {
        const auto route=p->stream_topology->route();
        saved["topology"]={{"root",p->stream_root},{"generation",route.generation},{"aggregator",route.aggregator},
            {"target",p->stream_topology->compute_target()},{"order",p->stream_topology->ready_order()},
            {"draining",route.draining},{"retiring",p->stream_retiring},{"retire_generation",p->stream_retire_generation}};
    }
    const auto raw=saved.dump();if(raw==p->saved_checkpoint)return;
    auto stmt=prepare(recovery_db_,"INSERT OR REPLACE INTO pools VALUES (?,?,?)");
    text(stmt.get(),1,p->session);text(stmt.get(),2,p->service);text(stmt.get(),3,raw);
    if(sqlite3_step(stmt.get())!=SQLITE_DONE)throw std::runtime_error(sqlite3_errmsg(recovery_db_));
    p->saved_checkpoint=raw;
}
void ReplicaRuntime::set_recovery_context(const std::string& sid,const std::string& service,const Json& context) {
    std::lock_guard<std::mutex> lock(mutex_);auto p=pools_.at({sid,service});p->recovery_context=context;persist_locked(p);
}
ReplicaRuntime::Json ReplicaRuntime::recovery_contexts() const {
    std::lock_guard<std::mutex> lock(mutex_);auto result=Json::array();
    for(const auto& [_,p]:pools_)if(!p->recovery_context.is_null())result.push_back({{"session_id",p->session},{"service_id",p->service},{"context",p->recovery_context}});
    return result;
}
void ReplicaRuntime::set_lifecycle(Launch launch,Stop stop,Publish publish) {
    std::lock_guard<std::mutex> lock(mutex_);
    launch_=std::move(launch);stop_=std::move(stop);publish_=std::move(publish);
}
void ReplicaRuntime::configure(const std::string& sid,const std::string& service,const Json& policy) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto key=std::make_pair(sid,service);
    if(pools_.count(key))return;
    auto pool=std::make_shared<Pool>();pool->session=sid;pool->service=service;pool->policy=policy;
    pool->members.emplace(service,Member{});
    if(policy.value("scheduling",Json::object()).contains("stream")) {
        pool->stream_root="r2r/replica_stream/"+sid+"/"+policy.at("token").get<std::string>();
        pool->stream_topology=std::make_unique<StreamTopology>(pool->stream_root);
        pool->stream_topology->prepare(service);
    }
    persist_locked(pool);pools_[key]=std::move(pool);
}
bool ReplicaRuntime::contains(const std::string& sid,const std::string& service) const {
    std::lock_guard<std::mutex> lock(mutex_);return pools_.count({sid,service});
}
bool ReplicaRuntime::owns(const std::string& sid,const std::string& step) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for(const auto& [key,pool]:pools_)if(key.first==sid && pool->members.count(step))return true;
    return false;
}
bool ReplicaRuntime::fresh(const Member& member) const {
    return !member.stopped && !member.retiring && !member.instance.empty() && Clock::now()-member.seen<std::chrono::seconds(3);
}
bool ReplicaRuntime::launch_one(const std::shared_ptr<Pool>& pool,const std::string& node) {
    std::string id;Launch launch;Json policy;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if(pool->closed || stopping_ || !launch_ || pool->serial>=128 || Clock::now()<pool->next_launch)return false;
        const auto stages=pool->policy.value("contract",Json::object())
            .value("extensions",Json::object()).value("r2r.replica_stages",Json::object());
        // Partial replicas use discovered devices, with one instance per device.
        if(node.empty() && !stages.empty() && pool->stream_topology &&
           !pool->policy["scheduling"]["stream"].contains("processing"))return false;
        for(const auto& [_,m]:pool->members)if(!node.empty() && !m.stopped &&
            (m.node_uid==node || m.requested_node==node))return false;
        size_t live=0;for(const auto& [_,m]:pool->members)if(!m.stopped)++live;
        if(live>=size_t(pool->policy["scheduling"].value("max_replicas",3)))return false;
        id="replica_"+pool->policy.at("token").get<std::string>().substr(0,12)+"_"+std::to_string(++pool->serial);
        Member member;member.requested_node=node;
        pool->members.emplace(id,std::move(member));policy=pool->policy;
        if(!node.empty())policy["__target_node"]=node;
        if(pool->stream_topology)pool->stream_topology->prepare(id);launch=launch_;
        pool->next_launch=Clock::now()+std::chrono::milliseconds(100);persist_locked(pool);
    }
    bool accepted=false;
    try {accepted=launch(pool->session,pool->service,id,policy);}catch(...) {}
    if(!accepted) {
        std::lock_guard<std::mutex> lock(mutex_);pool->members.at(id).stopped=true;
        pool->next_launch=Clock::now()+std::chrono::seconds(1);changed_.notify_all();
    }
    return accepted;
}
void ReplicaRuntime::quarantine(const std::shared_ptr<Pool>& pool,const std::string& id) {
    Stop stop;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto& member=pool->members.at(id);
        member.retiring=true;
        stop=stop_;
        changed_.notify_all();
    }
    if(stop)try {stop(pool->session,id);}catch(...) {}
}
void ReplicaRuntime::publish_topology_locked(const std::shared_ptr<Pool>& pool) {
    if(!pool->stream_fault.empty())return;
    const auto route=pool->stream_topology->route();
    Json members=Json::object();
    for(const auto& id:route.instances)members[id]=pool->members.at(id).instance;
    for(const auto& id:route.draining)members[id]=pool->members.at(id).instance;
    bool applied=!members.empty();
    for(const auto& [id,_]:members.items()) {
        const auto& member=pool->members.at(id);
        if(!fresh(member) || member.stream_applied_generation<route.generation)applied=false;
    }
    if(applied && Clock::now()>=pool->activate_after)pool->stream_committed=true;
    persist_locked(pool);
    if(publish_)for(const auto& [id,instance]:members.items())
        publish_("r2r/pubsub/"+pool->stream_root+"/control/"+id,
            {{"schema_version","r2r.replica_stream.topology.v1"},{"token",pool->policy["token"]},
             {"instance_id",instance},{"generation",route.generation},
             {"compute_target",pool->stream_topology->compute_target()},{"aggregator",route.aggregator},
             {"members",members},{"recovery_peer",route.recovery_peer},{"draining",route.draining},{"committed",pool->stream_committed}});
}
void ReplicaRuntime::event(const Json& event) {
    if(!event.is_object() || event.value("schema_version",Json())!="r2r.operation.v1")return;
    const auto sid=event.value("session_id",std::string()),id=event.value("service_id",std::string());
    std::lock_guard<std::mutex> lock(mutex_);
    for(auto& [key,pool]:pools_) {
        if(key.first!=sid || !pool->members.count(id))continue;
        auto& member=pool->members.at(id);
        const auto status=event.value("status",std::string());
        const bool streams=pool->policy.at("scheduling").contains("stream");
        if((status=="READY" || (streams && status=="STREAM_STATUS")) && !member.stopped) {
            if(streams && event.value("stream_status",Json::object()).value("protocol",0)!=2) return;
            const auto instance=event.value("instance_id",std::string());
            if(instance.empty() || (!member.instance.empty() && member.instance!=instance))return;
            member.instance=instance;member.node_uid=event.value("node_uid",std::string());member.seen=Clock::now();
            auto discovery=pool->discoveries.find(member.node_uid);
            if(discovery!=pool->discoveries.end() && (discovery->value("status",std::string())=="dispatched" ||
               discovery->value("status",std::string())=="launching")) {
                (*discovery)["status"]="ready";(*discovery)["step_id"]=id;(*discovery)["instance_id"]=instance;
            }
            if(event.contains("stream_status") && event["stream_status"].is_object()) {
                const auto backlog=event["stream_status"].value("pending",Json());
                if(backlog.is_number_unsigned() || backlog.is_number_integer())
                    member.stream_backlog=std::min<size_t>(backlog.get<uint64_t>(),65536);
                const auto work_ms=event["stream_status"].value("execution_ms",Json());
                if(work_ms.is_number() && std::isfinite(work_ms.get<double>()) && work_ms.get<double>()>=0)
                    member.stream_execution_ms=work_ms.get<double>();
                const auto generation=event["stream_status"].value("generation",Json());
                if(generation.is_number_unsigned() || generation.is_number_integer())
                    member.stream_applied_generation=std::max<uint64_t>(member.stream_applied_generation,generation.get<uint64_t>());
                const auto drained = event["stream_status"].value("drained_generation", Json());
                if (drained.is_number_unsigned()) member.stream_drained_generation = drained.get<uint64_t>();
                member.stream_peer_seeded=event["stream_status"].value("recovery_peer_seeded",false);
                member.stream_peer_revision=event["stream_status"].value("recovery_revision",uint64_t(0));
                member.stream_journal_revision=event["stream_status"].value("journal_revision",uint64_t(0));
                const auto received=event["stream_status"].value("received",Json());
                if(received.is_number_unsigned() || received.is_number_integer())
                    member.stream_received=received.get<uint64_t>();
                const auto completed=event["stream_status"].value("completed",Json());
                if(completed.is_number_unsigned() || completed.is_number_integer())
                    member.stream_completed=completed.get<uint64_t>();
                const auto samples=event["stream_status"].value("cycle_samples",Json());
                if(samples.is_number_unsigned() || samples.is_number_integer())
                    member.stream_cycle_samples=samples.get<uint64_t>();
                const auto period=event["stream_status"].value("cycle_period_ms",Json());
                if(period.is_number() && std::isfinite(period.get<double>()) && period.get<double>()>=0)
                    member.stream_cycle_period_ms=period.get<double>();
                const auto interval=event["stream_status"].value("output_interval_ms",Json());
                if(interval.is_number() && std::isfinite(interval.get<double>()) && interval.get<double>()>=0)
                    member.stream_output_interval_ms=interval.get<double>();
                const auto targets=event["stream_status"].value("cycle_targets",Json());
                if(targets.is_array() && targets.size()<=32)member.stream_cycle_targets=targets;
                // Timing rows belong to the aggregator's current topology, not
                // to the coordinator or to a previous incarnation of a replica.
                const auto routing=event["stream_status"].value("routing_members",Json());
                const auto policy=event["stream_status"].value("routing_policy",Json());
                if(pool->stream_topology && id==pool->stream_topology->route().aggregator &&
                   generation==pool->stream_generation && routing.is_array() && routing.size()<=128 &&
                   (policy=="predicted_completion" || policy=="fixed" || policy=="affinity" ||
                    policy=="broadcast" || policy=="stateful")) {
                    member.stream_routing_policy=policy.get<std::string>();
                    member.stream_routing_members=Json::array();
                    std::set<std::string> seen;
                    for(const auto& row:routing) {
                        if(!row.is_object() || !row.value("member",Json()).is_string() ||
                           !row.value("instance_id",Json()).is_string())continue;
                        const auto target=row["member"].get<std::string>();
                        const auto found=pool->members.find(target);
                        if(found==pool->members.end() || found->second.stopped ||
                           found->second.instance!=row["instance_id"] || !seen.insert(target).second)continue;
                        Json value={{"member",target},{"instance_id",row["instance_id"]}};
                        for(const auto* field:{"samples","assigned","probes","timeouts","failures","in_flight"}) {
                            const auto number=row.value(field,Json());
                            if(number.is_number_integer() && number>=0)value[field]=number;
                        }
                        for(const auto* field:{"e2e_ms","processing_ms","overhead_ms","predicted_completion_ms","last_sample_age_ms","retry_after_ms"}) {
                            const auto number=row.value(field,Json());
                            if(number.is_null() || (number.is_number() && std::isfinite(number.get<double>()) &&
                                                   number.get<double>()>=0))value[field]=number;
                        }
                        for(const auto* field:{"suspect","freshness_standby"})
                            if(row.value(field,Json()).is_boolean())value[field]=row[field];
                        member.stream_routing_members.push_back(std::move(value));
                    }
                }
            }
            if(pool->stream_topology) {
                try {
                    pool->stream_topology->prepare(id);
                    auto route=pool->stream_topology->ready(id);
                    pool->stream_generation=route.generation;
                    if(route.generation!=pool->stream_pending_generation) {
                        pool->stream_pending_generation=route.generation;
                        pool->stream_committed=false;
                    }
                    publish_topology_locked(pool);
                } catch(const std::exception&) {}
            }
        } else if(event.value("instance_id",std::string())==member.instance) {
            if(status=="STOPPED" || status=="FAULT")member.stopped=true;
            if(status=="OPERATION_COMPLETED" && event.contains("execution_ms") && event["execution_ms"].is_number()) {
                const double ms=event["execution_ms"].get<double>();
                if(std::isfinite(ms) && ms>0)member.execution_ms=.8*member.execution_ms+.2*ms;
            }
        }
        persist_locked(pool);changed_.notify_all();return;
    }
}
void ReplicaRuntime::state_event(const Json& event) {
    if(!event.is_object() || event.value("schema_version",Json())!="r2r.state.v1")return;
    std::lock_guard<std::mutex> lock(mutex_);
    auto it=pending_.find(event.value("correlation_id",std::string()));
    if(it==pending_.end() || !it->second.result.is_null())return;
    const auto& expected=it->second;
    if(event.value("session_id",std::string())!=expected.session || event.value("service_id",std::string())!=expected.service ||
       event.value("instance_id",std::string())!=expected.instance)return;
    it->second.result=event;changed_.notify_all();
}
ReplicaRuntime::Json ReplicaRuntime::control(const std::shared_ptr<Pool>& pool,const std::string& id,
        const std::string& command,Json context,Clock::time_point deadline,const std::shared_ptr<std::atomic<bool>>& cancelled) {
    std::string correlation;Json request;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if(pool->closed || stopping_)throw std::runtime_error("replica session closed");
        const auto& member=pool->members.at(id);
        if(member.instance.empty() || member.stopped)throw std::runtime_error("replica unavailable during state transfer");
        correlation=pool->policy.at("token").get<std::string>()+"_"+std::to_string(++correlation_);
        pending_[correlation]={pool->session,id,member.instance,Json()};
        request={{"schema_version","r2r.state.v1"},{"session_id",pool->session},{"service_id",id},
            {"instance_id",member.instance},{"correlation_id",correlation},{"command",command},
            {"token",pool->policy.at("token")},{"context",std::move(context)}};
    }
    auto erase=[&]{pending_.erase(correlation);};
    try {
        if(request.dump().size()>60000)throw std::runtime_error("state message exceeds 60 KiB; use application resource references");
        publish_("r2r/pubsub/operations/"+pool->session+"/task_services/state/"+id+"/command",request);
    } catch(...) {std::lock_guard<std::mutex> lock(mutex_);erase();throw;}
    std::unique_lock<std::mutex> lock(mutex_);
    while(pending_.at(correlation).result.is_null() && !pool->closed && !stopping_ &&
          !(cancelled && cancelled->load()) && Clock::now()<deadline)
        changed_.wait_for(lock,std::chrono::milliseconds(20));
    auto result=pending_.at(correlation).result;erase();
    if(pool->closed || stopping_ || pool->members.at(id).stopped)
        throw std::runtime_error("replica closed during state transfer");
    if(result.is_null())throw std::runtime_error("state acknowledgement unavailable; request is not replayed");
    if(!result.value("success",false))throw std::runtime_error("state hook failed: "+result.value("error",std::string("unknown")));
    return result.value("data",Json::object());
}
void ReplicaRuntime::synchronize(const std::shared_ptr<Pool>& pool,const std::string& id,
        Clock::time_point deadline,const std::shared_ptr<std::atomic<bool>>& cancelled) {
    // Caller holds pool.sync. The log order is a delivery order, not a promise
    // that application results observe a globally serializable shared state.
    Json initial,log;uint64_t baseline,cursor;bool initialized;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        initial=pool->initial;baseline=pool->snapshot_cursor;cursor=pool->members.at(id).cursor;log=pool->log;initialized=pool->members.at(id).initialized;
    }
    if(initial.is_null()) {
        auto value=control(pool,id,"export",{{"affinity_key",""},{"version",0},{"epoch",1}},deadline,cancelled);
        std::lock_guard<std::mutex> lock(mutex_);pool->initial=value;initial=value;
    } else if(!initialized || cursor<baseline) {
        control(pool,id,"import",{{"affinity_key",""},{"version",baseline},{"epoch",1},{"state",initial}},deadline,cancelled);
        cursor=baseline;
    }
    for(const auto& entry:log)if(entry.at("version").get<uint64_t>()>cursor)
        control(pool,id,"merge",entry,deadline,cancelled);
    std::lock_guard<std::mutex> lock(mutex_);pool->members.at(id).cursor=pool->cursor;pool->members.at(id).initialized=true;
}
ReplicaRuntime::Result ReplicaRuntime::invoke(const std::string& sid,const std::string& step,const Json& params,
        const std::shared_ptr<std::atomic<bool>>& cancelled,const Run& run) {
    const auto deadline=Clock::now()+std::chrono::milliseconds(params.value("request_timeout_ms",30000));
    std::shared_ptr<Pool> pool;std::string id,key;
    bool affinity=false,stateful=false,mergeable=false,owns_shard=false,dispatched=false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pool=pools_.at({sid,params.at("service").get<std::string>()});
        const auto& contract=pool->policy["scheduling"];
        affinity=contract.value("routing_mode",std::string("pool"))=="affinity";
        stateful=contract.value("stateful_handoff",false);
        mergeable=stateful && contract.value("state_model",std::string("partitioned"))=="mergeable";
        if(affinity) {
            if(!params.contains("affinity_key") || !params["affinity_key"].is_string() ||
                params["affinity_key"].get_ref<const std::string&>().empty() || params["affinity_key"].get_ref<const std::string&>().size()>256) {
                auto out=Result::error("scheduled affinity calls require a nonempty affinity_key (at most 256 bytes)");out.not_started=true;return out;
            }
            key=params["affinity_key"].get<std::string>();
            if(!pool->shards.count(key) && pool->shards.size()>=1024) {
                auto out=Result::error("affinity state limit reached");out.not_started=true;return out;
            }
        }
        if(pool->waiting.size()>=64) {auto out=Result::error("replica queue full");out.not_started=true;return out;}
        if(affinity)pool->shards.try_emplace(key);
        pool->waiting.push_back({step,key});
    }
    auto release=[&] {
        std::lock_guard<std::mutex> lock(mutex_);
        auto queued=std::find_if(pool->waiting.begin(),pool->waiting.end(),[&](const auto& queued){return queued.step==step;});
        if(queued!=pool->waiting.end())pool->waiting.erase(queued);
        if(!id.empty()) {pool->members.at(id).busy=false;pool->members.at(id).used=Clock::now();}
        if(owns_shard)pool->shards.at(key).busy=false;
        persist_locked(pool);
        changed_.notify_all();
    };
    try {
        Json state;uint64_t version=0,epoch=1;bool restore=false;
        for(;;) {
            std::unique_lock<std::mutex> lock(mutex_);
            if(pool->closed || !pool->stream_fault.empty() || stopping_ || (cancelled && cancelled->load()) || Clock::now()>=deadline) {
                lock.unlock();release();auto out=Result::error("replica unavailable before admission");out.not_started=true;return out;
            }
            Shard* shard=affinity?&pool->shards[key]:nullptr;
            if(shard && shard->faulted)throw std::runtime_error("partition state is uncertain; explicit application recovery is required");
            const auto position=std::find_if(pool->waiting.begin(),pool->waiting.end(),[&](const auto& queued){return queued.step==step;});
            // Preserve order within each key while letting independent keys pass.
            const bool turn=affinity ? std::none_of(pool->waiting.begin(),position,[&](const auto& queued){return queued.key==key;}) : position==pool->waiting.begin();
            if(turn && (!shard || !shard->busy)) {
                std::string selected;
                if(shard && !shard->owner.empty() && fresh(pool->members.at(shard->owner))) {
                    if(!pool->members.at(shard->owner).busy && !pool->members.at(shard->owner).draining)selected=shard->owner;
                } else {
                    std::vector<RouteCandidate> candidates;
                    for(const auto& [candidate,m]:pool->members)if(fresh(m) && !m.busy && !m.draining) {
                        if (pool->stream_topology && !pool->stream_topology->compute_target().empty() &&
                            candidate != pool->stream_topology->compute_target()) continue;
                        size_t owners=0;for(const auto& [_,s]:pool->shards)if(s.owner==candidate)++owners;
                        candidates.push_back({candidate,pool->service,InstanceState::Ready,true,0,double(owners),m.execution_ms});
                    }
                    selected=route_request(pool->service,std::nullopt,
                        std::chrono::duration<double,std::milli>(deadline-Clock::now()).count(),candidates).instance_id;
                }
                if(!selected.empty()) {
                    id=selected;pool->members.at(id).busy=true;pool->waiting.erase(position);
                    if(shard) {
                        restore=stateful && shard->owner!=id && !shard->state.is_null();
                        shard->busy=true;owns_shard=true;state=shard->state;version=shard->version;epoch=shard->epoch;
                        if(shard->owner!=id && !shard->owner.empty())++epoch;
                    }
                    persist_locked(pool);changed_.notify_all();break;
                }
            }
            const bool can_grow=(!pool->stream_topology || pool->stream_topology->compute_target().empty()) && (!shard || (!shard->busy && (shard->owner.empty() || !fresh(pool->members.at(shard->owner))))) && std::any_of(pool->members.begin(),pool->members.end(),[](const auto& m){return m.second.busy;}) &&
                std::none_of(pool->members.begin(),pool->members.end(),[](const auto& m){return !m.second.stopped && m.second.instance.empty();});
            lock.unlock();if(can_grow)launch_one(pool);lock.lock();
            changed_.wait_for(lock,std::chrono::milliseconds(20));
        }
        if(mergeable) {std::lock_guard<std::mutex> sync(pool->sync);synchronize(pool,id,deadline,cancelled);}
        else if(restore)control(pool,id,"import",{{"affinity_key",key},{"version",version},{"epoch",epoch},{"state",state}},deadline,cancelled);
        if(owns_shard) {
            std::lock_guard<std::mutex> lock(mutex_);
            auto& shard=pool->shards.at(key);shard.owner=id;shard.epoch=epoch;
        }
        auto request=params;request["service"]=id;
        request["__replica_context"]={{"affinity_key",key},{"version",version},{"epoch",epoch},
            {"state_format",pool->policy["scheduling"].value("state_format",std::string())}};
        dispatched=true;
        auto result=run(request);
        if(!result.success && stateful && !result.not_started)throw std::runtime_error("request failed with potentially modified state");
        if(result.success && stateful) {
            if(mergeable) {
                std::lock_guard<std::mutex> sync(pool->sync);
                auto delta=control(pool,id,"delta",{{"request_id",step},{"affinity_key",""},{"epoch",1}},deadline,cancelled);
                Json entry;std::vector<std::string> members;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    const auto next_cursor=pool->cursor+1;
                    entry={{"affinity_key",""},{"version",next_cursor},{"epoch",1},{"delta",delta},
                        {"update_id",pool->policy.at("token").get<std::string>()+":"+std::to_string(next_cursor)}};
                    const auto bytes=entry.dump().size();
                    if(pool->log_bytes+bytes>4*1024*1024)throw std::runtime_error("shared state delta log limit reached; wait for a checkpoint boundary");
                    pool->log.push_back(entry);pool->log_bytes+=bytes;pool->cursor=next_cursor;
                    for(const auto& [member,m]:pool->members)if(fresh(m))members.push_back(member);
                }
                for(const auto& member:members) {
                    try {synchronize(pool,member,deadline,cancelled);}catch(...) {quarantine(pool,member);if(member==id)throw;}
                }
                bool compact=false;
                {std::lock_guard<std::mutex> lock(mutex_);
                 compact=pool->log_bytes>65536 && std::none_of(pool->members.begin(),pool->members.end(),[&](const auto& m){return m.first!=id && m.second.busy;});}
                if(compact) {
                    auto snapshot=control(pool,id,"export",{{"affinity_key",""},{"version",pool->cursor},{"epoch",1}},deadline,cancelled);
                    std::lock_guard<std::mutex> lock(mutex_);pool->initial=snapshot;pool->snapshot_cursor=pool->cursor;pool->log=Json::array();pool->log_bytes=0;
                }
            } else {
                auto snapshot=control(pool,id,"export",{{"affinity_key",key},{"version",version+1},{"epoch",epoch}},deadline,cancelled);
                std::vector<std::string> members;
                {std::lock_guard<std::mutex> lock(mutex_);auto& shard=pool->shards.at(key);
                 const auto bytes=snapshot.dump().size();
                 const auto previous=shard.state.is_null()?0:shard.state.dump().size();
                 if(pool->state_bytes-previous+bytes>4*1024*1024)throw std::runtime_error("partition snapshot budget exceeded");
                 pool->state_bytes=pool->state_bytes-previous+bytes;shard.state=snapshot;shard.version=version+1;
                 for(const auto& [member,m]:pool->members)if(member!=id && fresh(m))members.push_back(member);}
                for(const auto& member:members)try {
                    control(pool,member,"import",{{"affinity_key",key},{"version",version+1},{"epoch",epoch},{"state",snapshot}},deadline,cancelled);
                } catch(...) {quarantine(pool,member);} // Recover followers from the coordinator snapshot.
            }
        }
        release();return result;
    } catch(const std::exception& error) {
        if(!id.empty() && stateful) {
            if(dispatched && owns_shard) {
                std::lock_guard<std::mutex> lock(mutex_);pool->shards.at(key).faulted=true;
            }
            quarantine(pool,id);
        }
        release();auto out=Result::error(std::string("replica state or routing failure: ")+error.what());
        out.not_started=!dispatched;return out;
    }
}
ReplicaRuntime::Json ReplicaRuntime::discovered(const std::string& sid,const std::string& service,
                                               const std::string& reporter,const Json& report) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto found=pools_.find({sid,service});
    if(found==pools_.end())throw std::invalid_argument("unknown replica pool");
    auto p=found->second;
    if(p->closed || stopping_ || !p->stream_topology || !p->stream_fault.empty() ||
       !p->stream_committed || !p->stream_topology->compute_target().empty())
        throw std::invalid_argument("replica pool is not accepting discovery reports");
    const auto route=p->stream_topology->route();
    const auto& aggregator=p->members.at(route.aggregator);
    if(!fresh(aggregator) || reporter!=aggregator.node_uid ||
       report.value("aggregator_step_id",std::string())!=route.aggregator ||
       report.value("aggregator_instance",std::string())!=aggregator.instance ||
       report.value("generation",uint64_t(0))!=route.generation)
        throw std::invalid_argument("stale or unauthorized aggregator discovery report");
    const auto node=report.at("node_uid").get<std::string>();
    const auto incarnation=report.at("executor_incarnation").get<std::string>();
    if(node.empty() || node.size()>256 || incarnation.empty() || incarnation.size()>256)
        throw std::invalid_argument("invalid discovered node identity");
    auto old=p->discoveries.find(node);
    if(old!=p->discoveries.end() && old->value("executor_incarnation",std::string())==incarnation &&
       old->value("status",std::string())!="rejected")
        return *old;
    if(p->discoveries.size()>=128 && old==p->discoveries.end())
        throw std::invalid_argument("replica discovery limit reached");
    for(const auto& [_,m]:p->members)if(!m.stopped && (m.node_uid==node || m.requested_node==node))
        return {{"node_uid",node},{"status","occupied"}};
    Json entry={{"node_uid",node},{"executor_incarnation",incarnation},{"status","pending"},
                {"reporter",reporter},{"aggregator_instance",aggregator.instance},{"generation",route.generation}};
    p->discoveries[node]=entry;
    return entry;
}
void ReplicaRuntime::tick() {
    std::vector<std::shared_ptr<Pool>> pools;
    {std::lock_guard<std::mutex> lock(mutex_);for(const auto& [_,p]:pools_)if(!p->closed)pools.push_back(p);}
    for(const auto& pool:pools) {
        std::vector<std::string> lost_stages;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto stages=pool->policy.value("contract",Json::object())
                .value("extensions",Json::object()).value("r2r.replica_stages",Json::object());
            if(pool->stream_topology && !stages.empty() &&
               !pool->policy["scheduling"]["stream"].contains("processing")) {
                const auto route=pool->stream_topology->route();
                for(const auto& id:route.instances) {
                    const auto& member=pool->members.at(id);
                    if(id!=route.aggregator && !member.instance.empty() &&
                       (member.stopped || Clock::now()-member.seen>=std::chrono::seconds(6)))
                        lost_stages.push_back(id);
                }
            }
        }
        for(const auto& id:lost_stages)lost(pool->session,id,false);
        bool grow=false;std::string discovered_node;std::vector<std::string> retire;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if(pool->closed || !pool->stream_fault.empty())continue;
            const auto& scheduling=pool->policy["scheduling"];
            size_t live=0;
            for(auto& [id,m]:pool->members)if(!m.stopped) {
                ++live;
                if(m.instance.empty() && !m.retiring && Clock::now()-m.seen>std::chrono::seconds(60)) {
                    m.retiring=true;retire.push_back(id);
                }
            }
            grow=live<size_t(scheduling.value("min_replicas",1));
            if(pool->stream_topology) {
                const auto now=Clock::now();
                const auto route=pool->stream_topology->route();
                auto aggregator=pool->members.find(route.aggregator);
                if(aggregator!=pool->members.end()) {
                    const auto& member=aggregator->second;
                    const bool ready=fresh(member) && pool->stream_committed &&
                        std::none_of(pool->members.begin(),pool->members.end(),[&](const auto& entry){return !entry.second.stopped && !fresh(entry.second);});
                    if(!pool->stream_retiring.empty()) {
                        auto& removed=pool->members.at(pool->stream_retiring);
                        if(ready && member.stream_drained_generation>=pool->stream_retire_generation && !removed.busy) {
                            const auto removed_id=pool->stream_retiring;
                            const auto next=pool->stream_topology->remove_drained(removed_id);
                            pool->stream_generation=pool->stream_pending_generation=next.generation;
                            pool->stream_committed=false;removed.retiring=true;
                            retire.push_back(removed_id);pool->stream_retiring.clear();
                            pool->underloaded_since=now;pool->last_decision="scale_in";
                            publish_topology_locked(pool);
                        }
                    } else if(ready && pool->stream_topology->compute_target().empty()) {
                        auto contract_json=scheduling;contract_json.erase("stream");
                        const auto contract=core::SchedulingContract::from_json(contract_json);
                        const size_t capacity=scheduling["stream"].value("queue_capacity",64);
                        bool pressure=member.stream_backlog>=std::max<size_t>(4,capacity/2),missed=false;
                        uint64_t misses=0,samples=member.stream_completed;
                        for(const auto& target:pool->policy.value("cycle_targets",Json::array()))
                            for(const auto& observed:member.stream_cycle_targets) {
                                if(!observed.is_object() || observed.value("id",std::string())!=target.value("id",std::string()))continue;
                                const auto count=observed.value("samples",uint64_t(0));
                                const auto rate=observed.value("miss_rate",0.0);
                                if(count>=3 && std::isfinite(rate) && rate>target.value("target_miss_rate",.02))missed=true;
                                samples=std::max(samples,observed.value("total_samples",uint64_t(0)));
                                misses=std::max(misses,observed.value("total_misses",uint64_t(0)));
                            }
                        pressure=pressure || (missed && member.stream_backlog>live);
                        const auto completed=samples>=pool->observed_completed?samples-pool->observed_completed:0;
                        const auto missed_delta=misses>=pool->observed_missed?misses-pool->observed_missed:0;
                        pool->controller.observe(pool->service,contract,{completed,std::min(completed,missed_delta),member.stream_backlog,
                            std::chrono::duration<double>(now-pool->observed_at).count(),false});
                        pool->observed_completed=samples;pool->observed_missed=misses;pool->observed_at=now;
                        std::vector<PlacementCandidate> choices;
                        if(pressure && member.stream_completed>=pool->stream_last_growth_completed+3) {
                            PlacementCandidate out;out.kind=PlacementKind::ScaleOut;out.service=pool->service;
                            out.contract_eligible=true;out.capacity_safe=true;out.current_replicas=int(live);
                            out.backlog_delta=-double(std::max<size_t>(1,member.stream_backlog));out.violations_delta=missed?-1:0;
                            out.resident_delta_gb=std::max(.001,contract.ram_mb/1024);choices.push_back(out);
                        }
                        const bool low=live>size_t(contract.min_replicas) && member.stream_backlog<=live-1 && (!missed || member.stream_backlog==0) &&
                            (member.stream_backlog==0 || (member.stream_output_interval_ms>0 && member.stream_execution_ms>0 &&
                             member.stream_execution_ms/member.stream_output_interval_ms<.65*double(live-1)));
                        if(!low || !pool->waiting.empty())pool->underloaded_since=now;
                        if(low && pool->waiting.empty() && now-pool->underloaded_since>=std::chrono::milliseconds(contract.idle_timeout_ms))
                            for(const auto& [id,m]:pool->members)if(id!=pool->service && id!=route.aggregator && fresh(m) && !m.busy && !m.draining &&
                                std::none_of(pool->shards.begin(),pool->shards.end(),[&](const auto& shard){return shard.second.owner==id;})) {
                                PlacementCandidate in;in.kind=PlacementKind::ScaleIn;in.service=pool->service;in.source_instance=id;
                                in.contract_eligible=true;in.capacity_safe=true;in.source_drained=true;in.current_replicas=int(live);
                                in.idle_s=std::chrono::duration<double>(now-pool->underloaded_since).count();
                                in.resident_delta_gb=-std::max(.001,contract.ram_mb/1024);choices.push_back(in);
                            }
                        const auto decision=pool->controller.choose({{pool->service,contract}},{},choices);
                        if(decision.action.kind==PlacementKind::ScaleOut) {
                            grow=true;pool->stream_last_growth_completed=member.stream_completed;
                            pool->underloaded_since=now;pool->last_decision="scale_out";
                        } else if(decision.action.kind==PlacementKind::ScaleIn) {
                            pool->stream_retiring=decision.action.source_instance;
                            pool->members.at(pool->stream_retiring).draining=true;
                            const auto next=pool->stream_topology->begin_remove(pool->stream_retiring);
                            pool->stream_retire_generation=next.generation;
                            pool->stream_generation=pool->stream_pending_generation=next.generation;
                            pool->stream_committed=false;pool->last_decision="draining";
                            publish_topology_locked(pool);
                        }
                    } else pool->underloaded_since=now;
                }
            }
            if(!pool->stream_topology && pool->waiting.empty())for(auto& [id,m]:pool->members)if(id!=pool->service && fresh(m) && !m.busy &&
                live>size_t(scheduling.value("min_replicas",1)) && Clock::now()-m.used>std::chrono::milliseconds(scheduling.value("idle_timeout_ms",30000))) {
                bool owns=false;for(const auto& [_,s]:pool->shards)if(s.owner==id)owns=true;
                if(!owns) {m.retiring=true;retire.push_back(id);--live;}
            }
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            size_t live=0;bool ready=true;
            for(const auto& [_,m]:pool->members)if(!m.stopped){++live;ready=ready && fresh(m);}
            if(!pool->closed && pool->stream_topology && pool->stream_committed && ready &&
               pool->stream_fault.empty() && pool->stream_retiring.empty() &&
               pool->stream_topology->compute_target().empty() &&
               live<size_t(pool->policy["scheduling"].value("max_replicas",3)) && Clock::now()>=pool->next_launch)
                for(auto& [node,entry]:pool->discoveries.items())if(entry["status"]=="pending") {
                    discovered_node=node;entry["status"]="launching";break;
                }
        }
        if(!discovered_node.empty()) {
            const bool accepted=launch_one(pool,discovered_node);
            std::lock_guard<std::mutex> lock(mutex_);
            auto& entry=pool->discoveries[discovered_node];
            if(entry.value("status",std::string())!="ready")entry["status"]=accepted?"dispatched":"rejected";
            if(accepted)pool->last_decision="node_discovered";
        } else if(grow)launch_one(pool);
        for(const auto& id:retire)quarantine(pool,id);
    }
}
void ReplicaRuntime::lost(const std::string& sid,const std::string& id,bool confirmed_stop) {
    std::lock_guard<std::mutex> lock(mutex_);
    for(auto& [key,p]:pools_)if(key.first==sid && p->members.count(id)) {
        auto& member=p->members.at(id);
        const auto previous=p->stream_topology?p->stream_topology->route():StreamRoute{};
        const bool stream_owner=p->stream_topology && previous.aggregator==id &&
            p->policy.at("scheduling").at("stream").contains("processing");
        if(stream_owner && (!confirmed_stop || !p->stream_committed || !member.stream_peer_seeded ||
            member.stream_peer_revision<member.stream_journal_revision ||
            member.stream_applied_generation!=previous.generation || previous.recovery_peer.empty() ||
            !fresh(p->members.at(previous.recovery_peer)))) {
            p->stream_fault=confirmed_stop?"RECOVERY_PEER_UNCONFIRMED":"AGGREGATOR_STOP_UNCONFIRMED";
            p->stream_committed=false;
            persist_locked(p);
            changed_.notify_all();
            continue;
        }
        member.stopped=true;
        auto discovery=p->discoveries.find(member.requested_node);
        if(discovery!=p->discoveries.end() && (discovery->value("status",std::string())=="dispatched" ||
           discovery->value("step_id",std::string())==id))
            (*discovery)["status"]="rejected";
        if(p->stream_topology && !member.instance.empty())try {
            if(p->stream_retiring==id)p->stream_retiring.clear();
            p->stream_topology->begin_remove(id);
            const auto route=p->stream_topology->remove_drained(id);
            p->stream_generation=p->stream_pending_generation=route.generation;
            p->stream_committed=false;
            if(stream_owner)p->activate_after=Clock::now()+std::chrono::milliseconds(2200);
            publish_topology_locked(p);
        } catch(const std::exception&) {}
        persist_locked(p);
    }
    changed_.notify_all();
}
ReplicaRuntime::Json ReplicaRuntime::route_stream(const std::string& sid, const std::string& service, const std::string& target) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = pools_.find({sid, service});
    if (it == pools_.end()) throw std::invalid_argument("unknown scheduled service");
    auto& pool = *it->second;
    if(!pool.stream_fault.empty())throw std::invalid_argument(pool.stream_fault);
    const auto& policy = pool.policy.at("scheduling");
    if (!pool.stream_topology || !policy.at("stream").contains("processing") ||
        (policy.value("stateful_handoff", false) && policy.value("state_model",std::string("partitioned"))!="partitioned"))
        throw std::invalid_argument("Stream compute migration requires port processing with stateless or partitioned state");
    if (!pool.stream_retiring.empty()) throw std::invalid_argument("wait for Stream scale-in drain");
    if (!pool.stream_committed) throw std::invalid_argument("wait for committed Stream topology");
    if (!target.empty()) {
        if (!pool.members.count(target) || !fresh(pool.members.at(target)))
            throw std::invalid_argument("Stream compute target is not ready");
        for (const auto& [id, member] : pool.members)
            if (id != target && member.busy) throw std::invalid_argument("another replica is serving a real request");
    }
    pool.stream_topology->route_compute_to(target);
    auto route = pool.stream_topology->route();
    if (pool.stream_generation != route.generation) {
        pool.stream_committed = false;
        pool.stream_generation = pool.stream_pending_generation = route.generation;
    }
    persist_locked(it->second);
    // The regular heartbeat publishes the generation. This receipt is not a drain acknowledgement.
    return {{"scope", "stream"}, {"generation", route.generation}, {"compute_target", target}, {"aggregator", route.aggregator}};
}
ReplicaRuntime::Json ReplicaRuntime::migrate(const std::string& sid,const std::string& service,const std::string& key,const std::string& target) {
    std::shared_ptr<Pool> pool;Json state;uint64_t version,epoch;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto found=pools_.find({sid,service});
        if(found==pools_.end())throw std::invalid_argument("unknown scheduled service");
        pool=found->second;
        if(!pool->shards.count(key) || pool->policy["scheduling"].value("state_model",std::string("partitioned"))!="partitioned" ||
           !pool->policy["scheduling"].value("stateful_handoff",false))throw std::invalid_argument("migration requires a known partitioned state key");
        auto& shard=pool->shards.at(key);
        if(shard.busy || shard.faulted || !pool->members.count(target) || !fresh(pool->members.at(target)) || pool->members.at(target).busy || shard.state.is_null())
            throw std::invalid_argument("migration requires an idle key, a ready idle target, and a confirmed snapshot");
        if(shard.owner==target)return {{"owner",target},{"epoch",shard.epoch},{"version",shard.version}};
        shard.busy=true;pool->members.at(target).busy=true;state=shard.state;version=shard.version;epoch=shard.epoch+1;
    }
    auto finish=[&](bool switched) {
        std::lock_guard<std::mutex> lock(mutex_);auto& shard=pool->shards.at(key);
        if(switched) {
            if(pool->closed || pool->members.at(target).stopped)throw std::runtime_error("migration target closed before switching");
            shard.owner=target;shard.epoch=epoch;
        }
        shard.busy=false;pool->members.at(target).busy=false;persist_locked(pool);pool->members.at(target).used=Clock::now();changed_.notify_all();
    };
    try {
        control(pool,target,"import",{{"affinity_key",key},{"version",version},{"epoch",epoch},{"state",state}},Clock::now()+std::chrono::seconds(5),nullptr);
        finish(true);return {{"owner",target},{"epoch",epoch},{"version",version}};
    }catch(...) {quarantine(pool,target);finish(false);throw;}
}
void ReplicaRuntime::close(const std::string& sid) {
    std::lock_guard<std::mutex> lock(mutex_);
    if(recovery_db_) {
        auto stmt=prepare(recovery_db_,"DELETE FROM pools WHERE session=?");text(stmt.get(),1,sid);
        if(sqlite3_step(stmt.get())!=SQLITE_DONE)throw std::runtime_error(sqlite3_errmsg(recovery_db_));
    }
    for(auto it=pools_.begin();it!=pools_.end();)if(it->first.first==sid) {it->second->closed=true;it=pools_.erase(it);}else ++it;
    changed_.notify_all();
}
void ReplicaRuntime::shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);stopping_=true;for(auto& [_,p]:pools_)p->closed=true;changed_.notify_all();
}
ReplicaRuntime::Json ReplicaRuntime::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);auto pools=Json::array();
    for(const auto& [_,p]:pools_)if(!p->closed) {
        auto members=Json::array();for(const auto& [id,m]:p->members)members.push_back({{"step_id",id},{"instance_id",m.instance},{"node_uid",m.node_uid},
            {"ready",fresh(m)},{"busy",m.busy},{"stream_backlog",m.stream_backlog},
             {"stream_received",m.stream_received},{"stream_completed",m.stream_completed},
             {"stream_cycle_samples",m.stream_cycle_samples},{"stream_cycle_period_ms",m.stream_cycle_period_ms},
             {"stream_output_interval_ms",m.stream_output_interval_ms},{"stream_cycle_targets",m.stream_cycle_targets},
             {"stream_applied_generation",m.stream_applied_generation},
            {"stopped",m.stopped},{"retiring",m.retiring},{"draining",m.draining},{"state_cursor",m.cursor},{"execution_ms",m.execution_ms}});
        auto shards=Json::array();for(const auto& [key,s]:p->shards)shards.push_back({{"affinity_key",key},{"owner",s.owner},{"version",s.version},{"epoch",s.epoch},{"busy",s.busy},{"faulted",s.faulted}});
        const auto aggregator_step=p->stream_topology?p->stream_topology->route().aggregator:std::string();
        const auto aggregator=p->members.find(aggregator_step);
        auto routing=Json::array();
        if(aggregator!=p->members.end())for(const auto& row:aggregator->second.stream_routing_members) {
            const auto found=p->members.find(row["member"].get<std::string>());
            if(found!=p->members.end() && !found->second.stopped && found->second.instance==row["instance_id"])
                routing.push_back(row);
        }
        pools.push_back({{"session_id",p->session},{"service_id",p->service},{"scheduling",p->policy["scheduling"]},
            {"members",members},{"shards",shards},{"aggregator_step_id",aggregator_step},
            {"aggregator_instance",aggregator==p->members.end()?std::string():aggregator->second.instance},
            {"aggregator_node",aggregator==p->members.end()?std::string():aggregator->second.node_uid},
            {"stream_compute_target",p->stream_topology?p->stream_topology->compute_target():std::string()},
            {"stream_routing_policy",aggregator==p->members.end()?std::string():aggregator->second.stream_routing_policy},
            {"stream_routing_members",routing},{"stream_discoveries",p->discoveries},
            {"stream_drained_generation",aggregator==p->members.end()?0:aggregator->second.stream_drained_generation},
            {"stream_fault",p->stream_fault},{"placement_decision",p->last_decision},{"stream_retiring",p->stream_retiring},{"topology_generation",p->stream_generation},{"topology_committed",p->stream_committed},
            {"waiting",p->waiting.size()},{"state_cursor",p->cursor},{"snapshot_cursor",p->snapshot_cursor},{"delta_log_bytes",p->log_bytes},{"snapshot_bytes",p->state_bytes},{"launch_attempts",p->serial},{"launch_limit",128}});
    }
    return pools;
}
} // namespace r2r::scheduling
