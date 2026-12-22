#include "r2r/core/task_launch_ledger.hpp"
#include <sqlite3.h>
#include <stdexcept>
#include <memory>
namespace r2r::core {
namespace {
using Statement=std::unique_ptr<sqlite3_stmt,decltype(&sqlite3_finalize)>;
Statement prepare(sqlite3* db,const char* sql) {
    sqlite3_stmt* stmt=nullptr;
    if(sqlite3_prepare_v2(db,sql,-1,&stmt,nullptr)!=SQLITE_OK)throw std::runtime_error(sqlite3_errmsg(db));
    return Statement(stmt,sqlite3_finalize);
}
void text(sqlite3_stmt* stmt,int index,const std::string& value) {sqlite3_bind_text(stmt,index,value.c_str(),value.size(),SQLITE_TRANSIENT);}
}
TaskLaunchLedger::TaskLaunchLedger(const std::string& path) {
    if(sqlite3_open(path.c_str(),&db_)!=SQLITE_OK){sqlite3_close(db_);db_=nullptr;throw std::runtime_error("cannot open launch ledger");}
    sqlite3_busy_timeout(db_,5000);
    if(sqlite3_exec(db_,"PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL; CREATE TABLE IF NOT EXISTS launches (id TEXT PRIMARY KEY, identity TEXT NOT NULL, receipt TEXT NOT NULL);",nullptr,nullptr,nullptr)!=SQLITE_OK)
        {sqlite3_close(db_);db_=nullptr;throw std::runtime_error("cannot initialize launch ledger");}
}
TaskLaunchLedger::~TaskLaunchLedger(){if(db_)sqlite3_close(db_);}
std::optional<nlohmann::json> TaskLaunchLedger::lookup(const std::string& id) {
    std::lock_guard<std::mutex> lock(mutex_);auto stmt=prepare(db_,"SELECT receipt FROM launches WHERE id=?");text(stmt.get(),1,id);
    auto rc=sqlite3_step(stmt.get());if(rc==SQLITE_DONE)return std::nullopt;
    if(rc!=SQLITE_ROW)throw std::runtime_error(sqlite3_errmsg(db_));
    return nlohmann::json::parse(reinterpret_cast<const char*>(sqlite3_column_text(stmt.get(),0)));
}
bool TaskLaunchLedger::reserve(const std::string& id,const nlohmann::json& identity,const nlohmann::json& receipt) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto stmt=prepare(db_,"INSERT OR IGNORE INTO launches VALUES (?,?,?)");
    text(stmt.get(),1,id);text(stmt.get(),2,identity.dump());text(stmt.get(),3,receipt.dump());
    if(sqlite3_step(stmt.get())!=SQLITE_DONE)throw std::runtime_error(sqlite3_errmsg(db_));
    if(sqlite3_changes(db_))return true;
    auto existing=prepare(db_,"SELECT identity FROM launches WHERE id=?");text(existing.get(),1,id);
    if(sqlite3_step(existing.get())!=SQLITE_ROW || identity.dump()!=reinterpret_cast<const char*>(sqlite3_column_text(existing.get(),0)))
        throw std::invalid_argument("RUN_REQUEST_CONFLICT");
    return false;
}
void TaskLaunchLedger::complete(const std::string& id,const nlohmann::json& receipt) {
    std::lock_guard<std::mutex> lock(mutex_);auto stmt=prepare(db_,"UPDATE launches SET receipt=? WHERE id=?");
    text(stmt.get(),1,receipt.dump());text(stmt.get(),2,id);
    if(sqlite3_step(stmt.get())!=SQLITE_DONE)throw std::runtime_error(sqlite3_errmsg(db_));
}
}
