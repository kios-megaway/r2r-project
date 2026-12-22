// Framework-owned request and management endpoints for Native handlers.
class NativeInvocation {
public:
    NativeInvocation(Module& module, Host& host, const PrimitiveSpec& spec, bool resident)
        : module_(module), host_(host), spec_(spec), declared_(module.declaration_json), resident_(resident),
          epoch_(identity()), instance_(identity()), desired_(Json::object()), applied_(Json::object()) {
        channel_=host_.params.value("channel",std::string());
        if(resident_) {
            require(identifier(host_.session) && identifier(host_.step) && identifier(channel_),"invalid service identity");
            require((module_.capabilities() & R2R_NATIVE_CAP_SERVE) || host_.params.value("__arbitration_only",false),"task service requires serve()");
            if(host_.params.value("__requires_arbitrate",false))require(module_.capabilities() & R2R_NATIVE_CAP_ARBITRATE,"task requires arbitrate()");
            root_="operations/"+host_.session+"/"+channel_;
        }
        history_limit_=host_.params.value("__arbitration_history_limit",256);
        require(history_limit_>=1 && history_limit_<=65536,"invalid request history limit");
        if(declared_.contains("config_schema"))desired_=configuration(host_.params.value("config",Json::object()));
        management_="step_management/"+host_.session+"/"+host_.step;
    }
    ~NativeInvocation() {
        stopping_=true;
        if(pump_.joinable())pump_.join();
        host_.request_cancelled={}; host_.status_report={};
    }
    Json run() {
        Json finite;
        if(!resident_)finite=finite_context();
        start();
        try {
            try { initialize(); }
            catch(const std::exception& error) {
                release(); transition("FAILED",{{"code","INITIALIZATION_FAILED"},{"message",error.what()}});
                if(!resident_ || !declared_.contains("config_schema"))throw;
            }
            Json result;
            if(resident_) {
                if(state_value()!="FAILED")ready();
                while(!worker_is_cancelled()) {
                    if(transport_failed_)throw std::runtime_error("native endpoint transport failed");
                    if(!maintain()) { std::this_thread::sleep_for(std::chrono::milliseconds(20)); continue; }
                    if(state_value()=="FAILED") { std::this_thread::sleep_for(std::chrono::milliseconds(20)); continue; }
                    Json request;
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        if(!inbox_.empty()) { request=std::move(inbox_.front()); inbox_.pop_front(); }
                    }
                    if(request.is_null()) {
                        if(std::chrono::steady_clock::now()-last_ready_>=std::chrono::milliseconds(250))ready();
                        std::this_thread::sleep_for(std::chrono::milliseconds(5)); continue;
                    }
                    process(request);
                    if(transport_failed_)throw std::runtime_error("native endpoint transport failed");
                }
                result={{"success",true},{"message","Service stopped"},{"data",Json::object()},{"exit_code",0}};
            } else {
                auto context=std::move(finite);
                transition("RUNNING");
                result=invoke(context);
                if(worker_is_cancelled()) result["success"]=false;
                transition(worker_is_cancelled()?"CANCELLED":result.at("success").get<bool>()?"COMPLETED":"FAILED");
                result["exit_code"]=0;
            }
            release();
            if(resident_)transition("STOPPED");
            stop();
            return result;
        } catch(const std::exception& error) {
            transition("FAILED",{{"code","EXECUTION_FAILED"},{"message",error.what()}});
            if(resident_)try { emit("FAULT",{{"message",error.what()}}); }catch(...){}
            try { release(); } catch(...) {}
            stop();
            throw;
        }
    }
private:
    class RequestValidationError : public std::invalid_argument {
    public:
        using std::invalid_argument::invalid_argument;
    };
    Module& module_;
    Host& host_;
    const PrimitiveSpec& spec_;
    const Json& declared_;
    bool resident_, initialized_=false;
    std::atomic<bool> cleanup_failed_{false};
    std::string channel_, root_, management_, epoch_, instance_, state_="INITIALIZING";
    Json desired_, applied_, error_=nullptr, health_={{"healthy",true},{"details",Json::object()}}, operation_=nullptr;
    int generation_=0, desired_revision_=1, applied_revision_=0, history_limit_=256;
    int64_t updated_=now_ms();
    std::mutex mutex_;
    std::thread pump_;
    std::atomic<bool> stopping_{false}, transport_failed_{false}, active_cancelled_{false};
    std::deque<Json> inbox_;
    std::set<std::string> cancelled_;
    std::map<std::string,std::pair<Json,Json>> history_, management_history_;
    Json active_=nullptr;
    std::chrono::steady_clock::time_point last_ready_;
    static int64_t now_ms() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    }
    static void require(bool valid,const std::string& error) { if(!valid)throw std::invalid_argument(error); }
    static bool identifier(const Json& value) {
        if(!value.is_string())return false;
        const auto& text=value.get_ref<const std::string&>();
        return !text.empty() && text.size()<=128 && std::all_of(text.begin(),text.end(),[](unsigned char c){
            return (c>='A' && c<='Z') || (c>='a' && c<='z') || (c>='0' && c<='9') || c=='_' || c=='-';
        });
    }
    static std::string identity() {
        unsigned char bytes[16];require(RAND_bytes(bytes,sizeof(bytes))==1,"native identity generation failed");
        const char* hex="0123456789abcdef";std::string text;
        for(auto c:bytes) { text+=hex[c>>4];text+=hex[c&15]; }return text;
    }
    static bool exact_fields(const Json& value,std::initializer_list<const char*> fields) {
        if(!value.is_object() || value.size()!=fields.size())return false;
        return std::all_of(fields.begin(),fields.end(),[&](const auto* field){return value.contains(field);});
    }
    Json configuration(const Json& value) {
        auto result=normalize_request_value(value,declared_.at("config_schema"),"config");
        require(result.dump().size()<=16384,"config exceeds 16 KiB");return result;
    }
    void subscribe(const std::string& id,const std::string& topic,size_t count) {
        WorkerZenohBridge::StreamOptions options;
        options.queue_max_messages=count;options.queue_max_bytes=count*65536;
        options.overflow_policy=WorkerZenohBridge::OverflowPolicy::DropNewest;
        std::string error;
        require(host_.bridge.declare_subscriber(id,"r2r/pubsub/"+topic,options,&error),error);
    }
    void publish(const std::string& topic,const Json& message) {
        const auto text=message.dump();require(text.size()<=65536,"control message exceeds 64 KiB");
        std::string error;
        if(!host_.bridge.declare_publisher("native:out:"+topic,"r2r/pubsub/"+topic,&error) ||
            !host_.bridge.publish("native:out:"+topic,text.data(),text.size(),&error)) {
            transport_failed_=true;throw std::runtime_error("native control publish failed: "+error);
        }
    }
    void emit(const std::string& status,Json fields=Json::object()) {
        fields.update(Json{{"schema_version","r2r.operation.v1"},{"session_id",host_.session},{"service_id",host_.step},
            {"instance_id",epoch_},{"status",status}});
        if(host_.params.value("__debug_trace",false)) {
            std::lock_guard<std::mutex> lock(mutex_);fields["generation"]=generation_;
        }
        publish(root_+"/events",fields);
    }
    void start() {
        host_.open();
        host_.request_cancelled=[this]{return active_cancelled_.load();};
        host_.status_report=[this](const Json& status) {
            std::lock_guard<std::mutex> lock(mutex_);health_=status;health_["updated_at_ms"]=now_ms();
        };
        if(identifier(host_.session) && identifier(host_.step))subscribe("native:management",management_+"/command",64);
        if(resident_) {
            subscribe("native:command",root_+"/command/"+host_.step,1);
            subscribe("native:control",root_+"/control/"+host_.step,64);
        }
        pump_=std::thread([this] {
            while(!stopping_) {
                for(const auto* id:{"native:management","native:control","native:command"}) {
                    if(stopping_)break;
                    if(!resident_ && std::strcmp(id,"native:management")!=0)continue;
                    if((host_.session.empty() || host_.step.empty()) && std::strcmp(id,"native:management")==0)continue;
                    std::vector<char> bytes;
                    if(!host_.bridge.read(id,0,bytes) || bytes.size()>65536)continue;
                    try {
                        const auto value=Json::parse(bytes.begin(),bytes.end());
                        if(std::strcmp(id,"native:management")==0)manage(value);
                        else if(std::strcmp(id,"native:control")==0)control(value);
                        else { std::lock_guard<std::mutex> lock(mutex_);
                            if(matches(value) && inbox_.empty())inbox_.push_back(value);
                        }
                    } catch(const std::exception&) {}
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        });
        if(resident_)emit("INITIALIZING");
    }
    void stop() {
        stopping_=true;if(pump_.joinable())pump_.join();
        host_.request_cancelled={};host_.status_report={};
    }
    void transition(const std::string& state,Json error=nullptr) {
        std::lock_guard<std::mutex> lock(mutex_);state_=state;error_=std::move(error);updated_=now_ms();
    }
    std::string state_value() {std::lock_guard<std::mutex> lock(mutex_);return state_;}
    void hook(int (*function)(void*,r2r_buffer_v1*)) {
        r2r_buffer_v1 error{};const int status=function(module_.instance,&error);module_.check(status,error);
    }
    void initialize() {
        require(!cleanup_failed_ && !module_.cleanup_failed,"previous cleanup failed; recycle the Worker");
        transition("INITIALIZING");
        Json config;int revision;
        {std::lock_guard<std::mutex> lock(mutex_);config=desired_;revision=desired_revision_;}
        initialized_=true;
        if(declared_.contains("config_schema")) {
            r2r_buffer_v1 error{};auto text=config.dump();
            const int status=module_.api->configure(module_.instance,text.c_str(),&error);module_.check(status,error);
        }
        hook(module_.api->setup);
        {std::lock_guard<std::mutex> lock(mutex_);applied_=config;applied_revision_=revision;++generation_;health_={{"healthy",true},{"details",Json::object()}};}
        transition(resident_?"READY":"RUNNING");
    }
    void release() {
        if(!initialized_)return;
        initialized_=false;
        try { hook(module_.api->teardown); }
        catch(...) { cleanup_failed_=true;module_.cleanup_failed=true;transition("FAILED",{{"code","CLEANUP_FAILED"}});throw; }
    }
    Json snapshot_locked() {
        auto bindings=[](const Json& config) {Json result=Json::object();for(const auto& item:config.items())
            if(item.value().is_string() && item.value().template get<std::string>().rfind("resource://",0)==0)result[item.key()]=item.value();return result;};
        return {{"schema_version","r2r.step.state.v1"},{"session_id",host_.session},{"step_id",host_.step},{"instance_id",instance_},
            {"state",state_},{"mode",resident_?"service":"step"},{"generation",generation_},{"desired_revision",desired_revision_},
            {"applied_revision",applied_revision_},{"restart_required",desired_revision_!=applied_revision_},
            {"config",desired_},{"applied_config",applied_},{"config_schema",declared_.value("config_schema",Json())},
            {"error",error_},{"health",health_},{"resource_bindings",bindings(desired_)},{"applied_resource_bindings",bindings(applied_)},
            {"operation",operation_},{"updated_at_ms",updated_},{"observed_at_ms",now_ms()},{"kind","primitive"},
            {"interface",{{"request_schema",declared_.value("request_schema",Json())},{"result_channels",declared_.value("result_channels",Json())}}},
            {"children",Json::array()},{"parent_step_id",host_.params.value("__parent_step_id",std::string())},
            {"capabilities",{{"query",true},{"children",false},{"bind_resource",resident_ && declared_.contains("config_schema") && !stopping_},
                {"configure",resident_ && declared_.contains("config_schema") && !stopping_},{"restart",resident_ && !cleanup_failed_}}}};
    }
    Json admit(const Json& message) {
        const auto command=message.value("command",std::string());
        auto reject=[](const char* code){return Json{{"accepted",false},{"code",code}};};
        if(command!="configure" && command!="bind_resource" && command!="restart")return reject("UNKNOWN_COMMAND");
        if(management_history_.size()>=256)return reject("HISTORY_FULL");
        if(stopping_ || state_=="STOPPING" || state_=="STOPPED" || state_=="COMPLETED" || state_=="CANCELLED")return reject("NOT_RUNNING");
        if(message.value("instance_id",std::string())!=instance_)return reject("STALE_INSTANCE");
        if(!message.contains("expected_revision") || !message["expected_revision"].is_number_integer() || message["expected_revision"]!=desired_revision_)
            return {{"accepted",false},{"code","REVISION_CONFLICT"},{"state",snapshot_locked()}};
        if(operation_.is_object() && (operation_["status"]=="PENDING" || operation_["status"]=="RUNNING"))return reject("OPERATION_PENDING");
        if(command=="configure" || command=="bind_resource") {
            if(!resident_)return reject("FINITE_STEP_RUNNING");
            Json value;
            if(command=="configure")value=message.at("config");
            else {
                const auto field=message.at("field").get<std::string>();
                const auto properties=declared_.value("config_schema",Json::object()).value("properties",Json::object());
                require(properties.contains(field) && properties[field].value("type",std::string())=="string","resource field must be a declared string");
                const auto reference=message.at("reference").get<std::string>();
                require(std::regex_match(reference,std::regex("resource://[0-9a-f]{64}")),"invalid resource reference");
                value=desired_;value[field]=reference;
            }
            desired_=configuration(value);++desired_revision_;updated_=now_ms();
            return {{"accepted",true},{"status","STAGED"},{"revision",desired_revision_},{"state",snapshot_locked()}};
        }
        if(!resident_)return reject("FINITE_STEP_REPLAY_FORBIDDEN");
        if(cleanup_failed_)return reject("CLEANUP_FAILED");
        if(!message.contains("expected_generation") || !message["expected_generation"].is_number_integer() || message["expected_generation"]!=generation_)
            return {{"accepted",false},{"code","GENERATION_CONFLICT"},{"state",snapshot_locked()}};
        operation_={{"request_id",message.at("request_id")},{"operation_id",message.at("request_id")},
            {"command","restart"},{"status","PENDING"},{"revision",desired_revision_}};
        return {{"accepted",true},{"status","PENDING"},{"operation",operation_}};
    }
    void manage(const Json& message) {
        if(!message.is_object() || message.value("schema_version",std::string())!="r2r.step.command.v1" ||
            message.value("session_id",std::string())!=host_.session || message.value("step_id",std::string())!=host_.step ||
            !message.contains("request_id") || !identifier(message["request_id"]))return;
        const auto request_id=message["request_id"].get<std::string>();
        const auto reply_id=message.value("reply_id",request_id);if(!identifier(reply_id))return;
        Json reply,body=message;body.erase("request_id");body.erase("reply_id");
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if(message.value("command",std::string())=="get")reply={{"accepted",true},{"state",snapshot_locked()}};
            else if(management_history_.count(request_id)) {
                const auto& old=management_history_.at(request_id);
                reply=old.first==body?old.second:Json{{"accepted",false},{"code","REQUEST_ID_CONFLICT"}};
            } else {
                try {reply=admit(message);}catch(const std::exception& error){reply={{"accepted",false},{"code","INVALID_CONFIGURATION"},{"message",error.what()}};}
                if(management_history_.size()<256)management_history_[request_id]={body,reply};
            }
        }
        reply["request_id"]=request_id;reply["reply_id"]=reply_id;publish(management_+"/reply",reply);
    }
    bool maintain() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if(!operation_.is_object() || operation_["status"]!="PENDING")return state_!="FAILED";
            operation_["status"]="RUNNING";
        }
        transition("RESTARTING");emit("INITIALIZING");
        try {
            release();
            if(worker_is_cancelled()) {std::lock_guard<std::mutex> lock(mutex_);operation_["status"]="CANCELLED";return false;}
            initialize();
            {std::lock_guard<std::mutex> lock(mutex_);operation_["status"]="SUCCEEDED";}
            ready();return true;
        } catch(const std::exception& error) {
            try {release();}catch(...){}
            transition("FAILED",{{"code","RESTART_FAILED"},{"message",error.what()}});
            {std::lock_guard<std::mutex> lock(mutex_);operation_["status"]="FAILED";}
            return false;
        }
    }
    bool matches(const Json& request) {
        return request.is_object() && request.value("session_id",std::string())==host_.session &&
            request.value("service_id",std::string())==host_.step && request.value("instance_id",std::string())==epoch_;
    }
    static void validate_grants(const Json& grants,const Json& activation) {
        require(grants.is_array() && !grants.empty() && grants.size()<=32,"expected 1..32 device grants");
        std::set<std::string> devices;Json authority;
        for(const auto& grant:grants) {
            require(exact_fields(grant,{"device","activation_id","authority_id","generation","fence"}),"invalid device grant fields");
            const auto device=grant.at("device").get<std::string>();
            require(std::regex_match(device,std::regex("[A-Za-z][A-Za-z0-9_.:/-]{0,127}")) && devices.insert(device).second &&
                grant.at("activation_id")==activation.at("activation_id") &&
                std::regex_match(grant.at("authority_id").get<std::string>(),std::regex("[a-f0-9]{32}")) &&
                grant.at("generation").is_number_integer() && grant.at("generation").get<int64_t>()>=1 &&
                grant.at("fence").is_number_integer() && grant.at("fence").get<int64_t>()>=1,"invalid device grant");
            Json next={grant["authority_id"],grant["generation"],grant["fence"]};
            require(authority.is_null() || authority==next,"device grants must belong to one acquisition");authority=next;
        }
    }
    void validate_invocation(const Json& value,const std::string& request_id) {
        require(exact_fields(value,{"invocation_id","parent_id","batch_id"}),"invalid invocation fields");
        for(const auto* key:{"invocation_id","parent_id","batch_id"})require(value[key].is_string() && value[key].get_ref<const std::string&>().size()<=512,"invalid invocation identity");
        const auto id=host_.session+"/"+request_id;
        require(value["invocation_id"]==id && value["parent_id"]!=id && !value["batch_id"].get_ref<const std::string&>().empty(),"invalid invocation identity");
        for(const auto* key:{"parent_id","batch_id"}) {const auto text=value[key].get<std::string>();require(text.empty() || text.rfind(host_.session+"/",0)==0,"cross-session invocation");}
    }
    Json validate_request(const Json& request) {
        require(matches(request),"request identity mismatch");
        static const std::set<std::string> fields={"schema_version","session_id","service_id","instance_id","operation_id","request_id","payload","interface","activation","device_grants","invocation"};
        for(const auto& field:request.items())require(fields.count(field.key()),"unknown request field");
        require(request.at("schema_version")=="r2r.operation.v1" && identifier(request.at("operation_id")) && identifier(request.at("request_id")) && request.contains("payload"),"invalid operation request");
        const auto interface=request.value("interface",std::string("serve"));
        require(interface=="serve" || interface=="arbitrate","invalid interface");
        if(request.contains("activation")) {
            const auto& activation=request["activation"];
            require(exact_fields(activation,{"session_id","scope_id","round","step_id","activation_id"}) && identifier(activation["scope_id"]) && identifier(activation["step_id"]) &&
                activation["session_id"]==host_.session && activation["activation_id"]==host_.session+"/"+request["request_id"].get<std::string>() &&
                activation["round"].is_number_integer() && activation["round"].get<int64_t>()>=1 && activation["round"].get<int64_t>()<=2147483647,"invalid activation");
        }
        if(request.contains("device_grants")) {require(request.contains("activation"),"device grants require activation");validate_grants(request["device_grants"],request["activation"]);}
        if(request.contains("invocation"))validate_invocation(request["invocation"],request["request_id"]);
        auto result=request;result["interface"]=interface;return result;
    }
    void ready() {
        if(worker_is_cancelled())return;
        emit("READY",{{"operation_protocol","r2r.operation.v1"}});last_ready_=std::chrono::steady_clock::now();
    }
    void control(const Json& message) {
        if(!exact_fields(message,{"schema_version","session_id","service_id","instance_id","request_id","command"}) || !matches(message) ||
            message["schema_version"]!="r2r.service.control.v1" || !identifier(message["request_id"]))return;
        const auto id=message["request_id"].get<std::string>();Json replay;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if(message["command"]=="cancel") {
                if(cancelled_.size()<64)cancelled_.insert(id);
                if(active_.is_object() && active_.value("request_id",std::string())==id)active_cancelled_=true;
            } else if(message["command"]=="query")for(const auto& row:history_)
                if(row.second.second.value("request_id",std::string())==id) {replay=row.second.second;break;}
        }
        if(!replay.is_null())publish(root_+"/events",replay);
    }
    Json finite_context() {
        auto activation=host_.params.value("__activation",Json{{"session_id",host_.session},{"scope_id",host_.step},{"round",1},
            {"step_id",host_.step},{"activation_id",host_.session+"/"+host_.step}});
        const auto id=activation.value("activation_id",std::string());const auto slash=id.find('/');
        const auto request=slash==std::string::npos?host_.step:id.substr(slash+1);
        Json context={{"params",host_.params},{"session_id",host_.session},{"step_id",host_.step},{"request_id",request},
            {"activation",activation},{"device_grants",host_.params.value("__device_grants",Json::array())}};
        if(host_.params.contains("__invocation")) {validate_invocation(host_.params["__invocation"],request);context["invocation"]=host_.params["__invocation"];}
        if(host_.params.contains("__device_grants"))validate_grants(context["device_grants"],activation);
        auto payload=host_.params;
        for(const auto& item:host_.params.items())if(item.key().rfind("__",0)==0 || item.key()=="channel")payload.erase(item.key());
        context["payload"]=normalize_primitive_request(spec_,payload,true);
        return context;
    }
    static void validate_decision(const Json& value) {
        require(value.is_object(),"arbitration must return an object");
        const auto kind=value.value("kind",std::string());
        const std::map<std::string,std::set<std::string>> fields={{"intent",{"kind","intent","slots","new_instance"}},
            {"update",{"kind","target","slots"}},{"cancel",{"kind","target","reason"}},{"unhandled",{"kind","reason"}}};
        require(fields.count(kind),"invalid arbitration kind");
        for(const auto& item:value.items())require(fields.at(kind).count(item.key()),"unknown arbitration field");
        for(const auto* field:{"intent","target"})if(value.contains(field))require(identifier(value[field]) && value[field].get_ref<const std::string&>().size()<=80,"invalid arbitration identifier");
        if(kind=="intent")require(value.contains("intent"),"intent is required");
        if(kind=="update")require(value.contains("slots"),"update requires slots");
        if(value.contains("slots"))require(value["slots"].is_object(),"slots must be an object");
        if(value.contains("new_instance"))require(value["new_instance"].is_boolean(),"new_instance must be boolean");
        if(value.contains("reason"))require(value["reason"].is_string(),"reason must be a string");
    }
    Json invoke(Json context) {
        const bool arbitration=context.value("interface",std::string("serve"))=="arbitrate";
        if(arbitration) {
            require(module_.capabilities() & R2R_NATIVE_CAP_ARBITRATE,"primitive does not implement arbitrate()");
            const auto& payload=context.at("payload");
            require(exact_fields(payload,{"event","context"}) && payload["event"].is_object() && payload["context"].is_object(),"invalid arbitration payload");
        } else {
            require(module_.capabilities() & R2R_NATIVE_CAP_SERVE,"primitive does not implement serve()");
            try {
                context["payload"]=normalize_primitive_request(spec_,context.at("payload"));
            } catch (const std::invalid_argument& error) {
                throw RequestValidationError(error.what());
            }
        }
        r2r_buffer_v1 output{};auto text=context.dump();
        const int status=module_.api->invoke(module_.instance,&host_.api,text.c_str(),&output);
        auto raw=module_.take(output);if(status<0)throw std::runtime_error(raw);
        auto result=Json::parse(raw);
        require(result.is_object() && result.at("success").is_boolean() && result.at("message").is_string() && result.contains("data"),"invalid native outcome");
        if(result.contains("checkpoint"))require(result["checkpoint"].is_object(),"checkpoint must be an object");
        if(result["success"].get<bool>()) {
            if(arbitration) {
                if(spec_.arbitration_protocol=="r2r.arbitration.v2") {
                    const auto& frozen=context.at("payload").at("context");
                    require(frozen.value("schema_version",std::string())=="r2r.arbitration.context.v2","v2 requires frozen context");
                    r2r::arbitration::admit(result.at("data"),frozen.at("base"));
                } else validate_decision(result.at("data"));
            }
            else {const auto error=validate_result_channels(spec_,result.at("data"));require(error.empty(),error);}
        }
        return result;
    }
    void process(const Json& raw) {
        Json request;
        try {request=validate_request(raw);}catch(const std::exception&){return;}
        const auto operation=request.at("operation_id").get<std::string>();Json replay;bool full;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto previous=history_.find(operation);
            if(previous!=history_.end()) {if(previous->second.first==request)replay=previous->second.second;else return;}
            full=history_.size()>=static_cast<size_t>(history_limit_);
            if(replay.is_null() && !full) {active_=request;active_cancelled_=cancelled_.count(request["request_id"]);}
        }
        if(!replay.is_null()) {publish(root_+"/events",replay);return;}
        if(full) {emit("REJECTED",{{"operation_id",operation},{"request_id",request.at("request_id")},{"message","instance history full; restart after draining"}});return;}
        transition("RUNNING");emit("OPERATION_STARTED",{{"operation_id",operation},{"request_id",request.at("request_id")}});
        auto context=request;context["params"]=host_.params;context["step_id"]=host_.step;
        Json result;
        try {
            result=(worker_is_cancelled() || active_cancelled_)?Json{{"success",false},{"message","cancelled before action"},{"data",Json::object()}}:invoke(context);
        } catch(const RequestValidationError& error) {
            result={{"success",false},{"message",error.what()},{"data",Json::object()}};
        } catch(const std::exception& error) {
            if(request["interface"]!="arbitrate")throw;
            result={{"success",false},{"message",error.what()},{"data",Json::object()}};
        }
        Json event={{"schema_version","r2r.operation.v1"},{"session_id",host_.session},{"service_id",host_.step},{"instance_id",epoch_},
            {"operation_id",operation},{"request_id",request.at("request_id")},{"data",result.at("data")},{"message",result.at("message")}};
        if(result.contains("checkpoint"))event["checkpoint"]=result["checkpoint"];
        {
            std::lock_guard<std::mutex> lock(mutex_);
            event["status"]=(worker_is_cancelled() || active_cancelled_)?"OPERATION_CANCELLED":result["success"].get<bool>()?"OPERATION_COMPLETED":"OPERATION_FAILED";
            history_[operation]={request,event};active_=nullptr;cancelled_.erase(request["request_id"].get<std::string>());active_cancelled_=false;
        }
        publish(root_+"/events",event);transition("READY");ready();
    }
};
