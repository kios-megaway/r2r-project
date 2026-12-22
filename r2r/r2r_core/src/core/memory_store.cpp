#include <r2r/core/memory_store.hpp>
#include <sqlite3.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <chrono>
#include <filesystem>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <memory>
#include <set>

namespace r2r::core {
namespace {
using Json=nlohmann::json;
using Statement=std::unique_ptr<sqlite3_stmt,decltype(&sqlite3_finalize)>;
constexpr int64_t global_bytes=256*1024*1024;
int64_t now_ms() {return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();}
void need(bool condition,const std::string& message,const std::string& code="INVALID_ARGUMENT") {
    if(!condition)throw MemoryError(code,message);
}
void sql(sqlite3* db,const char* command) {
    if(sqlite3_exec(db,command,nullptr,nullptr,nullptr)!=SQLITE_OK)throw MemoryError("MEMORY_STORAGE",sqlite3_errmsg(db));
}
Statement prepare(sqlite3* db,const char* query) {
    sqlite3_stmt* stmt=nullptr;
    if(sqlite3_prepare_v2(db,query,-1,&stmt,nullptr)!=SQLITE_OK)throw MemoryError("MEMORY_STORAGE",sqlite3_errmsg(db));
    return Statement(stmt,sqlite3_finalize);
}
void text(sqlite3_stmt* stmt,int index,const std::string& value) {sqlite3_bind_text(stmt,index,value.c_str(),value.size(),SQLITE_TRANSIENT);}
bool step(sqlite3* db,sqlite3_stmt* stmt) {
    auto result=sqlite3_step(stmt);
    if(result!=SQLITE_ROW && result!=SQLITE_DONE)throw MemoryError("MEMORY_STORAGE",sqlite3_errmsg(db));
    return result==SQLITE_ROW;
}
std::string column(sqlite3_stmt* stmt,int index) {return std::string(reinterpret_cast<const char*>(sqlite3_column_text(stmt,index)),sqlite3_column_bytes(stmt,index));}
int64_t number(const Json& params,const char* key,int64_t fallback,int64_t low,int64_t high) {
    auto v=params.value(key,Json(fallback));
    need(v.is_number_integer() && v>=low && v<=high,std::string(key)+" outside allowed range");
    return v.get<int64_t>();
}
std::string name(const Json& params,const char* key) {
    need(params.contains(key) && params[key].is_string(),std::string(key)+" must be a string");
    auto value=params[key].get<std::string>();
    need(!value.empty() && value.size()<=256 && value.find_first_of("\r\n\t") == std::string::npos && value.find('\0')==std::string::npos,std::string(key)+" must contain 1..256 bytes without control delimiters");
    return value;
}
std::string random_id() {
    unsigned char bytes[16];need(RAND_bytes(bytes,sizeof(bytes))==1,"cannot create memory identity","MEMORY_STORAGE");
    std::string id;for(auto byte:bytes){id+="0123456789abcdef"[byte>>4];id+="0123456789abcdef"[byte&15];}return id;
}
std::string fingerprint(const Json& value) {
    auto raw=value.dump();unsigned char bytes[SHA256_DIGEST_LENGTH];SHA256(reinterpret_cast<const unsigned char*>(raw.data()),raw.size(),bytes);
    std::string hash;for(auto byte:bytes){hash+="0123456789abcdef"[byte>>4];hash+="0123456789abcdef"[byte&15];}return hash;
}
void validate_messages(const Json& messages) {
    need(messages.is_array() && !messages.empty() && messages.size()<=256,"messages must contain 1..256 message objects");
    for(const auto& message:messages) {
        need(message.is_object(),"message must be an object");
        auto role=message.value("role",Json());
        need(role=="system" || role=="developer" || role=="user" || role=="assistant" || role=="tool","invalid message role");
        need(message.contains("content") || (role=="assistant" && message.contains("tool_calls")),"message needs content or assistant tool_calls");
        if(message.contains("content"))need(message["content"].is_string() || message["content"].is_array() || (role=="assistant" && message["content"].is_null()),"message content must be text, parts or assistant null");
        if(role=="tool")need(message.value("tool_call_id",Json()).is_string(),"tool message needs tool_call_id");
        if(message.contains("tool_calls"))need(role=="assistant" && message["tool_calls"].is_array(),"tool_calls must be an assistant array");
    }
}
struct Transaction {
    sqlite3* db;bool committed=false;
    explicit Transaction(sqlite3* db):db(db){sql(db,"BEGIN IMMEDIATE");}
    void commit(){sql(db,"COMMIT");committed=true;}
    ~Transaction(){if(!committed)sqlite3_exec(db,"ROLLBACK",nullptr,nullptr,nullptr);}
};
}

MemoryStore::MemoryStore(const std::string& path) {
    if(path!=":memory:") {
        auto parent=std::filesystem::path(path).parent_path();
        if(!parent.empty())std::filesystem::create_directories(parent);
        int fd=::open(path.c_str(),O_CREAT|O_RDWR|O_CLOEXEC|O_NOFOLLOW,0600);
        need(fd>=0,"cannot securely open memory database","MEMORY_STORAGE");
        auto rc=fchmod(fd,0600);::close(fd);need(rc==0,"cannot restrict memory database permissions","MEMORY_STORAGE");
    }
    if(sqlite3_open_v2(path.c_str(),&db_,SQLITE_OPEN_READWRITE|SQLITE_OPEN_CREATE|SQLITE_OPEN_FULLMUTEX,nullptr)!=SQLITE_OK) {
        if(db_)sqlite3_close(db_);db_=nullptr;throw MemoryError("MEMORY_STORAGE","cannot open memory database");
    }
    try {
        sqlite3_busy_timeout(db_,1000);
        sql(db_,"PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL; PRAGMA foreign_keys=ON; PRAGMA journal_size_limit=16777216; PRAGMA max_page_count=131072;"
            "CREATE TABLE IF NOT EXISTS memories(namespace TEXT NOT NULL, name TEXT NOT NULL, id TEXT PRIMARY KEY, revision INTEGER NOT NULL, turns TEXT NOT NULL, bytes INTEGER NOT NULL, updated INTEGER NOT NULL, expires INTEGER NOT NULL, ttl INTEGER NOT NULL, max_turns INTEGER NOT NULL, max_bytes INTEGER NOT NULL, UNIQUE(namespace,name));"
            "CREATE INDEX IF NOT EXISTS memories_expiry ON memories(expires);"
            "CREATE TABLE IF NOT EXISTS memory_receipts(memory_id TEXT NOT NULL REFERENCES memories(id) ON DELETE CASCADE, request_id TEXT NOT NULL, fingerprint TEXT NOT NULL, receipt TEXT NOT NULL, PRIMARY KEY(memory_id,request_id));");
    }catch(...){sqlite3_close(db_);db_=nullptr;throw;}
}
MemoryStore::~MemoryStore(){if(db_)sqlite3_close(db_);}

Json MemoryStore::call(const Json& params) {
    need(params.is_object() && params.dump().size()<=2*1024*1024,"memory request exceeds 2 MiB");
    const auto action=params.value("action",std::string("read"));
    const std::set<std::string> common={"action","namespace","key","node"};
    auto allowed=common;
    const std::map<std::string,std::set<std::string>> options={
        {"open",{"ttl_seconds","max_turns","max_bytes"}},{"read",{}},{"list",{"offset","limit"}},
        {"stats",{}},{"gc",{}},{"append",{"memory_id","expected_revision","request_id","messages","metadata"}},
        {"replace",{"memory_id","expected_revision","request_id","messages","metadata"}},
        {"clear",{"memory_id","expected_revision","request_id"}},{"delete",{"memory_id","expected_revision"}}};
    auto option=options.find(action);need(option!=options.end(),"unknown memory action");allowed.insert(option->second.begin(),option->second.end());
    for(const auto& field:params.items())need(allowed.count(field.key()),"unknown memory field: "+field.key());
    std::lock_guard<std::mutex> lock(mutex_);
    const auto now=now_ms();
    if(action=="stats") {
        auto stmt=prepare(db_,"SELECT COUNT(*),COALESCE(SUM(bytes),0) FROM memories WHERE expires>?");sqlite3_bind_int64(stmt.get(),1,now);step(db_,stmt.get());
        return {{"conversations",sqlite3_column_int64(stmt.get(),0)},{"bytes",sqlite3_column_int64(stmt.get(),1)},
                {"max_conversations",1024},{"max_bytes",global_bytes},{"schema_version","r2r.memory.v1"}};
    }
    if(action=="gc") {
        Transaction tx(db_);auto stmt=prepare(db_,"DELETE FROM memories WHERE expires<=?");sqlite3_bind_int64(stmt.get(),1,now);step(db_,stmt.get());
        auto removed=sqlite3_changes(db_);tx.commit();return {{"removed",removed}};
    }
    const auto ns=name(params,"namespace");
    if(action=="list") {
        auto offset=number(params,"offset",0,0,1000000),limit=number(params,"limit",100,1,256);
        auto stmt=prepare(db_,"SELECT name,id,revision,bytes,updated,expires FROM memories WHERE namespace=? AND expires>? ORDER BY name LIMIT ? OFFSET ?");
        text(stmt.get(),1,ns);sqlite3_bind_int64(stmt.get(),2,now);sqlite3_bind_int64(stmt.get(),3,limit+1);sqlite3_bind_int64(stmt.get(),4,offset);
        Json entries=Json::array();while(step(db_,stmt.get()))entries.push_back({{"key",column(stmt.get(),0)},{"memory_id",column(stmt.get(),1)},
            {"revision",sqlite3_column_int64(stmt.get(),2)},{"bytes",sqlite3_column_int64(stmt.get(),3)},{"updated_at_ms",sqlite3_column_int64(stmt.get(),4)},{"expires_at_ms",sqlite3_column_int64(stmt.get(),5)}});
        bool more=entries.size()>size_t(limit);if(more)entries.erase(entries.end()-1);
        return {{"entries",entries},{"has_more",more},{"next_offset",offset+entries.size()}};
    }
    const auto key=name(params,"key");
    std::unique_ptr<Transaction> tx;if(action!="read")tx=std::make_unique<Transaction>(db_);
    if(action=="open") {
        auto clean=prepare(db_,"DELETE FROM memories WHERE expires<=?");sqlite3_bind_int64(clean.get(),1,now);step(db_,clean.get());
        auto ttl=number(params,"ttl_seconds",86400,1,31536000),turns=number(params,"max_turns",128,1,1024),bytes=number(params,"max_bytes",1048576,1024,2*1048576);
        auto exists=prepare(db_,"SELECT 1 FROM memories WHERE namespace=? AND name=?");text(exists.get(),1,ns);text(exists.get(),2,key);
        if(!step(db_,exists.get())) {
            auto count=prepare(db_,"SELECT COUNT(*) FROM memories");step(db_,count.get());need(sqlite3_column_int64(count.get(),0)<1024,"memory conversation limit reached","MEMORY_LIMIT");
            auto create=prepare(db_,"INSERT INTO memories VALUES(?,?,?,0,'[]',2,?,?,?,?,?)");
            text(create.get(),1,ns);text(create.get(),2,key);text(create.get(),3,random_id());sqlite3_bind_int64(create.get(),4,now);sqlite3_bind_int64(create.get(),5,now+ttl*1000);
            sqlite3_bind_int64(create.get(),6,ttl);sqlite3_bind_int64(create.get(),7,turns);sqlite3_bind_int64(create.get(),8,bytes);step(db_,create.get());
        }
    }
    auto stmt=prepare(db_,"SELECT id,revision,turns,bytes,updated,expires,ttl,max_turns,max_bytes FROM memories WHERE namespace=? AND name=?");
    text(stmt.get(),1,ns);text(stmt.get(),2,key);need(step(db_,stmt.get()),"memory not found","MEMORY_NOT_FOUND");
    const auto id=column(stmt.get(),0);const auto revision=sqlite3_column_int64(stmt.get(),1),expires=sqlite3_column_int64(stmt.get(),5),ttl=sqlite3_column_int64(stmt.get(),6);
    need(expires>now,"memory expired","MEMORY_EXPIRED");
    auto turns=Json::parse(column(stmt.get(),2));const auto max_turns=sqlite3_column_int64(stmt.get(),7),max_bytes=sqlite3_column_int64(stmt.get(),8);
    Json snapshot={{"schema_version","r2r.memory.v1"},{"namespace",ns},{"key",key},{"memory_id",id},{"revision",revision},
        {"turns",turns},{"updated_at_ms",sqlite3_column_int64(stmt.get(),4)},{"expires_at_ms",expires},{"max_turns",max_turns},{"max_bytes",max_bytes},{"bytes",sqlite3_column_int64(stmt.get(),3)}};
    stmt.reset();
    if(action=="open" || action=="read") {if(tx)tx->commit();return snapshot;}
    need(params.value("memory_id",Json())==id,"memory identity changed; reopen and read before writing","MEMORY_CONFLICT");
    const auto expected=number(params,"expected_revision",-1,0,INT64_MAX-1);
    if(action=="delete") {
        need(expected==revision,"memory revision changed","MEMORY_CONFLICT");
        auto remove=prepare(db_,"DELETE FROM memories WHERE id=?");text(remove.get(),1,id);step(db_,remove.get());tx->commit();return {{"deleted",true},{"memory_id",id}};
    }
    auto request=name(params,"request_id"),hash=fingerprint(params);
    auto receipt=prepare(db_,"SELECT fingerprint,receipt FROM memory_receipts WHERE memory_id=? AND request_id=?");text(receipt.get(),1,id);text(receipt.get(),2,request);
    if(step(db_,receipt.get())) {
        need(column(receipt.get(),0)==hash,"request ID reused with different content","MEMORY_IDENTITY_CONFLICT");
        auto result=Json::parse(column(receipt.get(),1));result["duplicate"]=true;receipt.reset();tx->commit();return result;
    }
    receipt.reset();need(expected==revision,"memory revision changed; regenerate against a fresh snapshot","MEMORY_CONFLICT");
    auto count=prepare(db_,"SELECT COUNT(*) FROM memory_receipts WHERE memory_id=?");text(count.get(),1,id);step(db_,count.get());need(sqlite3_column_int64(count.get(),0)<4096,"memory receipt limit reached; open a new conversation","MEMORY_LIMIT");count.reset();
    if(action=="clear")turns=Json::array();
    else {
        need(params.contains("messages"),"messages required");validate_messages(params["messages"]);
        auto metadata=params.value("metadata",Json::object());need(metadata.is_object() && metadata.dump().size()<=16384,"metadata must be an object of at most 16 KiB");
        if(action=="replace")turns=Json::array();
        turns.push_back({{"messages",params["messages"]},{"metadata",metadata},{"request_id",request},{"created_at_ms",now}});
    }
    auto raw=turns.dump();need(turns.size()<=size_t(max_turns) && raw.size()<=size_t(max_bytes),"memory capacity exceeded; compact or start a new conversation","MEMORY_LIMIT");
    auto total=prepare(db_,"SELECT COALESCE(SUM(bytes),0) FROM memories");step(db_,total.get());need(sqlite3_column_int64(total.get(),0)-snapshot["bytes"].get<int64_t>()+int64_t(raw.size())<=global_bytes,"global memory byte limit reached","MEMORY_LIMIT");total.reset();
    auto update=prepare(db_,"UPDATE memories SET turns=?,bytes=?,revision=revision+1,updated=?,expires=? WHERE id=?");
    text(update.get(),1,raw);sqlite3_bind_int64(update.get(),2,raw.size());sqlite3_bind_int64(update.get(),3,now);sqlite3_bind_int64(update.get(),4,now+ttl*1000);text(update.get(),5,id);step(db_,update.get());
    Json result={{"memory_id",id},{"revision",revision+1},{"duplicate",false},{"turn_count",turns.size()},{"bytes",raw.size()},{"expires_at_ms",now+ttl*1000}};
    auto save=prepare(db_,"INSERT INTO memory_receipts VALUES(?,?,?,?)");text(save.get(),1,id);text(save.get(),2,request);text(save.get(),3,hash);text(save.get(),4,result.dump());step(db_,save.get());
    tx->commit();return result;
}
}
