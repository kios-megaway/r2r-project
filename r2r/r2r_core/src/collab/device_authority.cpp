#include <r2r/collab/device_authority.hpp>
#include <r2r/collab/task_control.hpp>
#include <sqlite3.h>
#include <sys/file.h>
#include <fcntl.h>
#include <unistd.h>
#include <filesystem>
#include <regex>
#include <stdexcept>
#include <algorithm>
#include <memory>

namespace r2r::collab {
namespace {
class Statement {
public:
    sqlite3_stmt* stmt = nullptr;
    explicit Statement(sqlite3* db,const char* sql) {
        if(sqlite3_prepare_v2(db,sql,-1,&stmt,nullptr)!=SQLITE_OK)throw std::runtime_error(sqlite3_errmsg(db));
    }
    ~Statement() {sqlite3_finalize(stmt);}
    void text(int index,const std::string& value) {
        if(sqlite3_bind_text(stmt,index,value.c_str(),-1,SQLITE_TRANSIENT)!=SQLITE_OK)throw std::runtime_error("device ledger bind failed");
    }
    bool row() {
        const auto rc=sqlite3_step(stmt);
        if(rc!=SQLITE_ROW && rc!=SQLITE_DONE)throw std::runtime_error(sqlite3_errmsg(sqlite3_db_handle(stmt)));
        return rc==SQLITE_ROW;
    }
    std::string string(int i) {return reinterpret_cast<const char*>(sqlite3_column_text(stmt,i));}
};
struct Transaction {
    sqlite3* db;
    bool committed=false;
    explicit Transaction(sqlite3* db):db(db) {
        if(sqlite3_exec(db,"BEGIN IMMEDIATE",nullptr,nullptr,nullptr)!=SQLITE_OK)throw std::runtime_error(sqlite3_errmsg(db));
    }
    void commit() {
        if(sqlite3_exec(db,"COMMIT",nullptr,nullptr,nullptr)!=SQLITE_OK)throw std::runtime_error(sqlite3_errmsg(db));
        committed=true;
    }
    ~Transaction() {if(!committed)sqlite3_exec(db,"ROLLBACK",nullptr,nullptr,nullptr);}
};
}
void DeviceAuthority::exec(const char* sql) {
    if(sqlite3_exec(db_,sql,nullptr,nullptr,nullptr)!=SQLITE_OK)throw std::runtime_error(sqlite3_errmsg(db_));
}
DeviceAuthority::DeviceAuthority(const std::string& path) {
    if(path.empty())throw std::invalid_argument("device ledger path is required");
    try {
        const auto parent=std::filesystem::path(path).parent_path();
        if(!parent.empty())std::filesystem::create_directories(parent);
        lock_fd_=open((path+".lock").c_str(),O_RDWR|O_CREAT|O_CLOEXEC,0600);
        if(lock_fd_<0 || flock(lock_fd_,LOCK_EX|LOCK_NB)!=0)throw std::runtime_error("device ledger already owned or inaccessible: "+path);
        if(sqlite3_open_v2(path.c_str(),&db_,SQLITE_OPEN_READWRITE|SQLITE_OPEN_CREATE|SQLITE_OPEN_FULLMUTEX,nullptr)!=SQLITE_OK)
            throw std::runtime_error("cannot open device ledger: "+path);
        sqlite3_busy_timeout(db_,2000);
        exec("PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL; PRAGMA foreign_keys=ON;");
        Transaction tx(db_);
        exec("CREATE TABLE IF NOT EXISTS device_authority (id INTEGER PRIMARY KEY CHECK(id=1), version INTEGER NOT NULL, authority TEXT NOT NULL, generation INTEGER NOT NULL, serial INTEGER NOT NULL);"
             "INSERT OR IGNORE INTO device_authority VALUES(1,1,lower(hex(randomblob(16))),0,0);"
             "CREATE TABLE IF NOT EXISTS task_device_actions (activation TEXT PRIMARY KEY, session TEXT NOT NULL, step TEXT NOT NULL, primitive TEXT NOT NULL, devices TEXT NOT NULL, grants TEXT NOT NULL, state TEXT NOT NULL, receipt TEXT, updated INTEGER NOT NULL DEFAULT(CAST(strftime('%s','now') AS INTEGER)));"
             "CREATE TABLE IF NOT EXISTS task_devices (device TEXT PRIMARY KEY, activation TEXT NOT NULL REFERENCES task_device_actions(activation));");
        Statement meta(db_,"SELECT version,authority FROM device_authority WHERE id=1");
        if(!meta.row() || sqlite3_column_int(meta.stmt,0)!=1)throw std::runtime_error("unsupported device ledger version");
        authority_id_=meta.string(1);
        exec("UPDATE device_authority SET generation=generation+1 WHERE id=1;"
             "UPDATE task_device_actions SET state='UNKNOWN',updated=CAST(strftime('%s','now') AS INTEGER) WHERE state!='RELEASED';");
        Statement generation(db_,"SELECT generation FROM device_authority WHERE id=1");generation.row();
        generation_=sqlite3_column_int64(generation.stmt,0);tx.commit();
    } catch(...) {
        if(db_)sqlite3_close_v2(db_);
        if(lock_fd_>=0)close(lock_fd_);
        throw;
    }
}
DeviceAuthority::~DeviceAuthority() {
    if(db_)sqlite3_close_v2(db_);
    if(lock_fd_>=0)close(lock_fd_);
}
std::vector<std::string> DeviceAuthority::validate_devices(const Json& devices) {
    if(!devices.is_array() || devices.empty() || devices.size()>32)throw std::invalid_argument("devices requires 1..32 unique device identifiers");
    static const std::regex pattern("[A-Za-z][A-Za-z0-9_.:/-]{0,127}");
    std::set<std::string> unique;
    for(const auto& device:devices) {
        if(!device.is_string() || !std::regex_match(device.get<std::string>(),pattern) || !unique.insert(device.get<std::string>()).second)
            throw std::invalid_argument("devices must be unique ASCII identifiers beginning with a letter");
    }
    return {unique.begin(),unique.end()};
}
DeviceAuthority::Json DeviceAuthority::acquire(const std::string& session,const std::string& step,
                                               const std::string& primitive,const Json& devices) {
    const auto names=validate_devices(devices);
    if(session.empty() || step.empty() || session.find('/')!=std::string::npos || step.find('/')!=std::string::npos)
        throw std::invalid_argument("invalid device activation identity");
    const auto activation=session+"/"+step;
    std::lock_guard<std::mutex> lock(mutex_);Transaction tx(db_);
    if(!action_locked(activation).is_null())throw std::runtime_error("device activation already recorded; no replay: "+activation);
    for(const auto& device:names) {
        Statement check(db_,"SELECT activation FROM task_devices WHERE device=?");check.text(1,device);
        if(check.row())throw std::runtime_error("DEVICE_BUSY: "+device+" held by "+check.string(0));
    }
    exec("UPDATE device_authority SET serial=serial+1 WHERE id=1");
    Statement seq(db_,"SELECT serial FROM device_authority WHERE id=1");seq.row();
    const auto fence=sqlite3_column_int64(seq.stmt,0);
    Json grants=Json::array();
    for(const auto& device:names)grants.push_back({{"device",device},{"activation_id",activation},
        {"authority_id",authority_id_},{"generation",generation_},{"fence",fence}});
    Statement insert(db_,"INSERT INTO task_device_actions(activation,session,step,primitive,devices,grants,state) VALUES(?,?,?,?,?,?,'RUNNING')");
    insert.text(1,activation);insert.text(2,session);insert.text(3,step);insert.text(4,primitive);
    insert.text(5,Json(names).dump());insert.text(6,grants.dump());insert.row();
    for(const auto& device:names) {
        Statement grant(db_,"INSERT INTO task_devices VALUES(?,?)");grant.text(1,device);grant.text(2,activation);grant.row();
    }
    tx.commit();inflight_.insert(activation);return grants;
}
DeviceAuthority::Json DeviceAuthority::action_locked(const std::string& activation) {
    Statement query(db_,"SELECT session,step,primitive,devices,grants,state,receipt,updated FROM task_device_actions WHERE activation=?");
    query.text(1,activation);if(!query.row())return nullptr;
    Json out={{"activation_id",activation},{"session_id",query.string(0)},{"step_id",query.string(1)},
        {"primitive",query.string(2)},{"devices",Json::parse(query.string(3))},{"grants",Json::parse(query.string(4))},
        {"state",query.string(5)},{"in_flight",inflight_.count(activation)>0},{"updated",sqlite3_column_int64(query.stmt,7)}};
    if(sqlite3_column_type(query.stmt,6)!=SQLITE_NULL)out["receipt"]=Json::parse(query.string(6));
    return out;
}
bool DeviceAuthority::valid_receipt(const Json& action,const Json& receipt) const {
    return TaskControl::confirmed_stop({{"stop_receipt",receipt}},action.at("activation_id")) &&
        receipt.contains("grants") && receipt["grants"]==action["grants"];
}
bool DeviceAuthority::settle(const std::string& activation,const Json& grants,const Json& data,bool killed,bool not_started,bool executor_returned) {
    std::lock_guard<std::mutex> lock(mutex_);Transaction tx(db_);
    const auto action=action_locked(activation);
    if(action.is_null() || grants!=action["grants"])throw std::runtime_error("device grant mismatch on completion");
    if(action["state"]=="RELEASED")return true;
    Json receipt=data.is_object()?data.value("stop_receipt",Json()):Json();
    const bool stopped=executor_returned && !killed && (not_started || valid_receipt(action,receipt));
    Statement update(db_,"UPDATE task_device_actions SET state=?,receipt=?,updated=CAST(strftime('%s','now') AS INTEGER) WHERE activation=?");
    update.text(1,stopped?"RELEASED":"UNKNOWN");update.text(2,receipt.dump());update.text(3,activation);update.row();
    if(stopped) {
        Statement release(db_,"DELETE FROM task_devices WHERE activation=?");release.text(1,activation);release.row();
    }
    tx.commit();if(executor_returned)inflight_.erase(activation);return stopped;
}
void DeviceAuthority::abandon_session(const std::string& session) {
    std::lock_guard<std::mutex> lock(mutex_);
    Statement update(db_,"UPDATE task_device_actions SET state='UNKNOWN',updated=CAST(strftime('%s','now') AS INTEGER) WHERE session=? AND state!='RELEASED'");
    update.text(1,session);update.row();
}
DeviceAuthority::Json DeviceAuthority::held() {
    std::lock_guard<std::mutex> lock(mutex_);Json actions=Json::array();
    Statement query(db_,"SELECT DISTINCT activation FROM task_devices ORDER BY activation");
    while(query.row())actions.push_back(action_locked(query.string(0)));
    return actions;
}
DeviceAuthority::Json DeviceAuthority::action(const std::string& activation) {
    std::lock_guard<std::mutex> lock(mutex_);return action_locked(activation);
}
DeviceAuthority::Json DeviceAuthority::reconcile(const std::string& activation,const Json& receipt) {
    std::lock_guard<std::mutex> lock(mutex_);Transaction tx(db_);
    auto action=action_locked(activation);
    if(action.is_null())throw std::invalid_argument("unknown device activation");
    if(inflight_.count(activation))throw std::runtime_error("device executor still in flight; wait for its return before reconciliation");
    if(!valid_receipt(action,receipt))throw std::invalid_argument("reconciliation requires an exact stopped receipt with original grants");
    if(action["state"]=="RELEASED") {
        if(action.value("receipt",Json())!=receipt)throw std::invalid_argument("conflicting terminal device receipt");
        return action;
    }
    if(action["state"]!="UNKNOWN")throw std::runtime_error("only UNKNOWN device actions can be reconciled");
    Statement update(db_,"UPDATE task_device_actions SET state='RELEASED',receipt=?,updated=CAST(strftime('%s','now') AS INTEGER) WHERE activation=?");
    update.text(1,receipt.dump());update.text(2,activation);update.row();
    Statement release(db_,"DELETE FROM task_devices WHERE activation=?");release.text(1,activation);release.row();tx.commit();
    return action_locked(activation);
}
}
