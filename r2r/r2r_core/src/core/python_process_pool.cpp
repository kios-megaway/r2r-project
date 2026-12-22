#include "r2r/core/packaged_runtime.hpp"
// The Worker process pool on the side of daemon, which shares memory with Worker through a pipeline frame and by name.
// The Python interpreter is located in an independent Worker and this document does not rely on Python ABI.
#include "r2r/core/python_process_pool.hpp"
#include "r2r/core/process_cpu_affinity.hpp"
#include "r2r/core/native_primitive.hpp"
#include "r2r/core/worker_pipe_codec.hpp"
#include "r2r/core/worker_time.hpp"
#include <spdlog/spdlog.h>
#include <unistd.h>
#include <sys/wait.h>
#include <signal.h>
#include <fcntl.h>      // for fcntl/dup2 FD_CLOEXEC（fork+exec Worker）
#include <cstring>
#include <cstdlib>      // for getenv（resolve_worker_bin）
#include <sys/resource.h>
#include <sys/prctl.h>
#include <set>
#include <vector>       // For argv
#include <arpa/inet.h> // for htonl/ntohl

#ifdef __linux__
#include <sched.h>     // for sched_setaffinity, CPU_ZERO, CPU_SET
#include <errno.h>     // for errno
#endif

// daemon's list of environmental variables. fork inherits the envp that constructs worker (unistd.h does not guarantee)
// Declare environ, the most visible statement).
extern "C" char** environ;

namespace r2r::core {

// =============================================================================
// PythonWorkerProcedure
// =============================================================================

PythonWorkerProcess::~PythonWorkerProcess() {
    stop();
}

namespace {
// Position the r2r_worker executable. After packing, the daemon and worker are in <pkg>/bin/; the tree is being developed
// build/bin/. Priority is given to R2R_WORKER_BIN visual coverage, followed by a /proc/self/exe equivalent directory,
// "r2r_worker" (execvp Processing) on PATH was finally withdrawn.
std::string resolve_worker_bin() {
    if (const char* env = std::getenv("R2R_WORKER_BIN"); env && env[0]) return env;
    char buf[4096];
    ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = '\0';
        std::string self(buf);
        auto slash = self.find_last_of('/');
        if (slash != std::string::npos) {
            std::string cand = self.substr(0, slash + 1) + "r2r_worker";
            if (::access(cand.c_str(), X_OK) == 0) return cand;
        }
    }
    const char* path = std::getenv("PATH");
    std::string search = path ? path : "";
    size_t begin = 0;
    do {
        auto end = search.find(':', begin);
        std::string dir = search.substr(begin, end == std::string::npos ? end : end - begin);
        std::string candidate = (dir.empty() ? "." : dir) + "/r2r_worker";
        if (::access(candidate.c_str(), X_OK) == 0) return candidate;
        if (end == std::string::npos) break;
        begin = end + 1;
    } while (true);
    return "r2r_worker";
}
}  // namespace

bool PythonWorkerProcess::start(const std::string& script_dir, int worker_id,
                                const std::string& zenoh_config_json,
                                const std::string& cancel_shm, size_t cancel_slot,
                                size_t cancel_count, const std::string& time_shm,
                                const std::string& worker_bin_override,
                                const std::string& venv_site,
                                const std::string& python_home,
                                const std::vector<int>& cpu_cores) {
    this->worker_id = worker_id;
    std::optional<PackagedRuntime> packaged_runtime;
    try {
        packaged_runtime = PackagedRuntime::discover();
    } catch (const std::exception& e) {
        spdlog::error("[ProcessPool] Runtime startup failed: {}", e.what());
        return false;
    }

    // CLOEXEC prevents sibling Workers from keeping each other's pipes alive.
    if (::pipe2(pipe_to_worker, O_CLOEXEC) < 0) return false;
    if (::pipe2(pipe_from_worker, O_CLOEXEC) < 0) {
        close(pipe_to_worker[0]); close(pipe_to_worker[1]);
        pipe_to_worker[0] = pipe_to_worker[1] = -1;
        return false;
    }

    // Named Environment: override is not empty but uses it (including '/', not PATH); otherwise, default.
    const std::string worker_bin =
        worker_bin_override.empty() ? resolve_worker_bin() : worker_bin_override;
    if (::access(worker_bin.c_str(), X_OK) != 0) {
        spdlog::error("[ProcessPool] Worker executable is unavailable: {}", worker_bin);
        for (int& fd : pipe_to_worker) { close(fd); fd = -1; }
        for (int& fd : pipe_from_worker) { close(fd); fd = -1; }
        return false;
    }

    // ================================================================
    // Key for async-signal-safe fork: all malloc/ strings / environmental operations at fork
    // ** Previously** (Father process, single/multi-line process is safe)
    // async-signal-safe system calls (dup2/fcntl/close/execve).
    //
    // Why do you have to do that? (Run-time dynamic expansion prerequisite): daemon runs over multiple lines.
    // (Zenoh tokio et al.) Other threads at any given time may hold malloc 's arena lock.
    // fork uses lines only for cloning, and those locks in the sub-process are stopped in a "locked, holder does not exist" state;
    // If subprocesses are adjusted before exec malloc (std::string/std::vector/setenv/execvp)
    // PATH will be permanently locked. So here's the prefix for argv, envp, digital strings.
    // The C pointer + execve (Current Paths with Direct Access) is only used in the child process.
    // envp, no PATH, no environ.
    // ================================================================
    const int WIN = 10, WOUT = 11;
    // Numerical parameter string (father process construction, life cycle covered after fork returns)
    const std::string s_in    = std::to_string(WIN);
    const std::string s_out   = std::to_string(WOUT);
    const std::string s_wid   = std::to_string(worker_id);
    const std::string s_cslot = std::to_string(cancel_slot);
    const std::string s_ccount= std::to_string(cancel_count);

    struct Limit { int resource; struct rlimit value; };
    std::vector<Limit> worker_limits;
    for(const auto& setting:std::vector<std::pair<const char*,int>>{{"R2R_WORKER_MEMORY_BYTES",RLIMIT_AS},
            {"R2R_WORKER_CPU_SECONDS",RLIMIT_CPU},{"R2R_WORKER_OPEN_FILES",RLIMIT_NOFILE}}) {
        const char* text=std::getenv(setting.first);
        if(!text)continue;
        try {
            size_t consumed=0;const auto number=std::stoull(text,&consumed);
            if(!*text || consumed!=std::strlen(text) || *text=='-' || number==0 ||
               number>=static_cast<unsigned long long>(RLIM_INFINITY) || (setting.second==RLIMIT_NOFILE && number<12))
                throw std::invalid_argument("invalid worker limit");
            const rlim_t limit=static_cast<rlim_t>(number);
            worker_limits.push_back({setting.second,{limit,limit}});
        } catch(const std::exception&) {
            spdlog::error("[ProcessPool] Invalid {}",setting.first);
            close(pipe_to_worker[0]);close(pipe_to_worker[1]);close(pipe_from_worker[0]);close(pipe_from_worker[1]);
            pipe_to_worker[0]=pipe_to_worker[1]=pipe_from_worker[0]=pipe_from_worker[1]=-1;
            return false;
        }
    }
    const char* privilege_setting=std::getenv("R2R_WORKER_NO_NEW_PRIVS");
    const bool no_new_privileges=privilege_setting && std::strcmp(privilege_setting,"1")==0;
    if(privilege_setting && std::strcmp(privilege_setting,"0")!=0 && !no_new_privileges) {
        spdlog::error("[ProcessPool] R2R_WORKER_NO_NEW_PRIVS must be 0 or 1");
        close(pipe_to_worker[0]);close(pipe_to_worker[1]);close(pipe_from_worker[0]);close(pipe_from_worker[1]);
        pipe_to_worker[0]=pipe_to_worker[1]=pipe_from_worker[0]=pipe_from_worker[1]=-1;
        return false;
    }
    std::set<std::string> allowed_environment;
    const char* allowlist=std::getenv("R2R_WORKER_ENV_ALLOWLIST");
    if(allowlist) {
        std::string names=allowlist;size_t begin=0;
        while(begin<names.size()) {
            const auto end=names.find(',',begin);
            allowed_environment.insert(names.substr(begin,end==std::string::npos?end:end-begin));
            if(end==std::string::npos)break;begin=end+1;
        }
        // Interpreter and dynamic linker paths are part of the operator's runtime configuration.
        for(const auto* name:{"PATH","LANG","LC_ALL","PYTHONPATH","PYTHONHOME","PYTHONIOENCODING","PYTHONUTF8","LD_LIBRARY_PATH","LD_PRELOAD","R2R_CXX_RUNTIME"})
            allowed_environment.insert(name);
    }

    // argv (c_str, all on the CoW-to-subprocess valid for /)
    std::vector<const char*> argv;
    argv.push_back(worker_bin.c_str());
    argv.push_back("--in-fd");      argv.push_back(s_in.c_str());
    argv.push_back("--out-fd");     argv.push_back(s_out.c_str());
    argv.push_back("--worker-id");  argv.push_back(s_wid.c_str());
    argv.push_back("--script-dir"); argv.push_back(script_dir.c_str());
    if (!cancel_shm.empty()) {
        argv.push_back("--cancel-shm");   argv.push_back(cancel_shm.c_str());
        argv.push_back("--cancel-slot");  argv.push_back(s_cslot.c_str());
        argv.push_back("--cancel-count"); argv.push_back(s_ccount.c_str());
    }
    if (!time_shm.empty()) {
        argv.push_back("--time-shm"); argv.push_back(time_shm.c_str());
    }
    argv.push_back(nullptr);

    // Prepare environment overrides before fork; the child only calls execve.
    std::vector<std::string> env_storage;
    {
        // Named environments replace the package default instead of combining Python ABIs.
        const bool has_pythonpath_override = !venv_site.empty();
        const bool has_pythonhome_override = !python_home.empty();
        auto skip_key = [](const char* e, const char* key) {
            size_t klen = std::strlen(key);
            return std::strncmp(e, key, klen) == 0 && e[klen] == '=';
        };
        for (char** ep = environ; ep && *ep; ++ep) {
            if(allowlist) {
                const char* equal=std::strchr(*ep,'=');
                if(!equal || !allowed_environment.count(std::string(*ep,equal-*ep)))continue;
            }

            if (skip_key(*ep, "R2R_WORKER_PYTHON_HOME_OVERRIDE") ||
                skip_key(*ep, "R2R_WORKER_VENV_SITE_OVERRIDE") ||
                skip_key(*ep, "R2R_ZENOH_CONFIG") ||
                (has_pythonpath_override && skip_key(*ep, "PYTHONPATH")) ||
                (has_pythonhome_override && skip_key(*ep, "PYTHONHOME"))) {
                continue;
            }
            env_storage.emplace_back(*ep);
        }
        if (!zenoh_config_json.empty()) {
            env_storage.emplace_back("R2R_ZENOH_CONFIG=" + zenoh_config_json);
        }
        if (!venv_site.empty()) {
            const char* old = packaged_runtime ? nullptr : std::getenv("PYTHONPATH");
            std::string pp = (old && old[0]) ? (venv_site + ":" + old) : venv_site;
            env_storage.emplace_back("PYTHONPATH=" + pp);
        }
        if (!python_home.empty()) {
            env_storage.emplace_back("PYTHONHOME=" + python_home);
        }
        if (packaged_runtime) {
            if (!python_home.empty())
                env_storage.emplace_back("R2R_WORKER_PYTHON_HOME_OVERRIDE=" + python_home);
            if (!worker_bin_override.empty() || !venv_site.empty() || !python_home.empty())
                env_storage.emplace_back("R2R_WORKER_VENV_SITE_OVERRIDE=" + venv_site);
        }
        // No locale environment (docker/systemd/ssh) without LANG, embedded CPython does not do C locale rotations,
        // stdout code is ASCII - any Chinese print (including r2r_worker_stream.install's own log) is dropped
        // UnicodeEncodeError, flow /pubsub injection failed, in the primitive FAILED. Command line python3 is automatically forced.
        // UTF-8, so it's not visible on the developers. User visible settings do not cover the values.
        if (!std::getenv("PYTHONIOENCODING")) env_storage.emplace_back("PYTHONIOENCODING=utf-8");
        if (!std::getenv("PYTHONUTF8")) env_storage.emplace_back("PYTHONUTF8=1");
    }
    std::vector<const char*> envp;
    envp.reserve(env_storage.size() + 1);
    for (const auto& s : env_storage) envp.push_back(s.c_str());
    envp.push_back(nullptr);

#ifdef __linux__
    const auto startup_cpu_mask = ProcessCpuAffinity::mask(cpu_cores);
#endif
    // 2. Fork subprocess
    pid = fork();
    if (pid < 0) {
        spdlog::error("[ProcessPool] fork() failed: {}", strerror(errno));
        close(pipe_to_worker[0]); close(pipe_to_worker[1]);
        close(pipe_from_worker[0]); close(pipe_from_worker[1]);
        pipe_to_worker[0] = pipe_to_worker[1] = -1;
        pipe_from_worker[0] = pipe_from_worker[1] = -1;
        return false;
    }

    if (pid == 0) {
        // = = subprocess: dup2 conduit to fixed fd, exec independent r2r_worker==
        // Close the fd of the parent process
        close(pipe_to_worker[1]);    // Father's Writingend
        close(pipe_from_worker[0]);  // Father's Readend

        // Read the / writer dup to the specified fixed fd (WIN=10=in, WOUT=11=out, parent process)
        // Defined) and clear CLOEXEC to survive across exec. Below are all async-signal-safe
        // System call (fcntl/dup2/close/execve), no more malloc/ strings in sub-process segments
        // /setenv - These are ready in front of the parent process fork (see note above).
        //
        // (a) Collision trap (a worker always starts and dies, read: Invalid argument):
        // Daemon Long Run, Zenoh/tokio is full of low fd, free fd water level flattened, and then pipe()
        // The original fd returned may happen to fall on [WIN, WOUT]. The old term "dup2(src,'s target ) +"
        // src!='s target is close(src), which can cause self-inflicted injuries: pipe_from_worker[1]==10, for example.
        // dup2(to[0],10), turn it off and finish it off. close(10), turn off the newly built WIN; exec after.
        // Zenoh's epoll_create1 grabs the minimum free time fd=10, the first read(fd=10) in the main cycle
        // epoll fd on the EINVAL, the worker starts and dies. fd increases monotonously with a constant index collision.
        // Reform: dup2 before moving the source that falls within the target range fd to [WOUT+1, →] (F_DUPFD takes)
        // dup2 and the end close no longer touch WIN/WOUT.
        auto relocate_out_of_range = [&](int fd) -> int {
            if (fd < WIN || fd > WOUT) return fd;  // It's not in the target area. No move.
            int moved = fcntl(fd, F_DUPFD, WOUT + 1);
            if (moved < 0) _exit(127);
            close(fd);
            return moved;
        };
        int in_src = relocate_out_of_range(pipe_to_worker[0]);
        int out_src = relocate_out_of_range(pipe_from_worker[1]);

        if (dup2(in_src, WIN) < 0 || dup2(out_src, WOUT) < 0) {
            _exit(127);
        }
        // Clear CLOEXEC (new fd out of dup2 default not CLOEXEC, here visible)
        fcntl(WIN, F_SETFD, fcntl(WIN, F_GETFD) & ~FD_CLOEXEC);
        fcntl(WOUT, F_SETFD, fcntl(WOUT, F_GETFD) & ~FD_CLOEXEC);
        // Turn off source fd (if not equal to target number) after removal.
        // Unmoved spaces may only be equal to the target number (jumped by guard), so WIN/WOUT will never be missed here.
        if (in_src != WIN) close(in_src);
        if (out_src != WOUT) close(out_src);

        // Worker does not respond directly to the terminal/service manager's termination signal: Ctrl-C sends SIGINT to the whole front-office process group, which is the only way to stop the terminal/service manager.
        // Systemd (KillMode=control-group) and timeout will also send SIGTERM to the group.
        // Quits, and the permanent assignment skips the collaborative cancellation of daemon and the reverse sequence of the Job layer. The signal is ignored.
        // (SIG_IGN cross execve reservations; CPython see SIGINT ignored without KeyboardInterrupt processors)
        // Ended by daemon off-pipe (Worker reads EOF exit) or overtime SIGKILL. daemon is the same when killed.
        // EOF, Worker will not be orphaned. sigaction is async-signal-safe.
        {
            struct sigaction ign;
            memset(&ign, 0, sizeof(ign));
            ign.sa_handler = SIG_IGN;
            sigemptyset(&ign.sa_mask);
            sigaction(SIGTERM, &ign, nullptr);
            sigaction(SIGINT, &ign, nullptr);
        }

        // Argv/envp is ready in front of the parent process fork (see comment above).
        //   - transmits absolute path worker_bin (override with '/', resolve_worker_bin returns absolute
        //     Path, do not take the PATH search for execvp (that would be getenv+stat, possibly malloc).
        //   - transmits envp arrays, without setenv to global environ (which may also be malloc).
        // Full async-signal-safe.
#ifdef __linux__
        if (!cpu_cores.empty()) {
            cpu_set_t actual;
            if (::sched_setaffinity(0, sizeof(startup_cpu_mask), &startup_cpu_mask) != 0 ||
                ::sched_getaffinity(0, sizeof(actual), &actual) != 0 ||
                !CPU_EQUAL(&startup_cpu_mask, &actual)) _exit(126);
        }
#endif
        for(const auto& limit:worker_limits)if(setrlimit(limit.resource,&limit.value)!=0)_exit(126);
        if(no_new_privileges && prctl(PR_SET_NO_NEW_PRIVS,1,0,0,0)!=0)_exit(126);
        execve(worker_bin.c_str(), const_cast<char* const*>(argv.data()),
               const_cast<char* const*>(envp.data()));
        // Only if you fail will you return.
        _exit(127);
    }

    // == sync, corrected by elderman
    // Close fd to subprocessend
    close(pipe_to_worker[0]);    // Readend for Subs
    close(pipe_from_worker[1]);  // A sub-writingend
    pipe_to_worker[0] = pipe_from_worker[1] = -1;

    alive.store(true);
    busy.store(false);

    spdlog::info("[ProcessPool] Worker {} started via exec (PID={}, bin={}{})",
                 worker_id, pid, worker_bin,
                 environment.empty() ? "" : (", env=" + environment));
    return true;
}

void PythonWorkerProcess::request_stop() {
    if (pid <= 0) return;

    // Closing the pipe will allow the read() of the subprocess to return to EOF, to trigger an elegant exit.
    // Even if alive is false (worker collapse): fd itself still needs to be released.
    if (pipe_to_worker[1] >= 0) {
        close(pipe_to_worker[1]);
        pipe_to_worker[1] = -1;
    }
    if (pipe_from_worker[0] >= 0) {
        close(pipe_from_worker[0]);
        pipe_from_worker[0] = -1;
    }
}

bool PythonWorkerProcess::try_reap() {
    if (pid <= 0 || reaped) return true;

    int status = 0;
    pid_t result = waitpid(pid, &status, WNOHANG);

    if (result == pid) {
        reaped = true;
        alive.store(false);
        spdlog::info("[ProcessPool] Worker PID={} exited", pid);
        return true;
    }

    if (result < 0) {
        // ECHILD: has been recovered elsewhere (or has never been a sub-process of the process) without having to wait
        if (errno == ECHILD) {
            reaped = true;
            alive.store(false);
            return true;
        }
        spdlog::warn("[ProcessPool] waitpid(PID={}) 失败: {}", pid, strerror(errno));
        return false;
    }

    return false;  // result == 0, the subprocess is still operational
}

void PythonWorkerProcess::force_kill_and_reap() {
    if (pid <= 0 || reaped) return;

    spdlog::warn("[ProcessPool] Worker PID={} timeout, sending SIGKILL", pid);
    kill(pid, SIGKILL);
    // SIGKILL can't block, block and wait. It won't hang.
    pid_t r = waitpid(pid, nullptr, 0);
    if (r == pid || (r < 0 && errno == ECHILD)) {
        reaped = true;
    }
    alive.store(false);
}

void PythonWorkerProcess::stop() {
    request_stop(); // Reaped processes still own pipe descriptors in the parent.
    if (pid <= 0 || reaped) return;

    // Plasma process exits itself (maximum 2 seconds)
    for (int i = 0; i < 20; ++i) {
        if (try_reap()) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    force_kill_and_reap();
}

// =============================================================================
// PythonProcessPool Achieved
// =============================================================================

PythonProcessPool::~PythonProcessPool() {
    shutdown();
}

bool PythonProcessPool::init(const std::string& script_dir, int pool_size, const std::string& zenoh_config_json,
                             const std::vector<PoolEnvironment>& environments, int max_size,
                             int idle_timeout_ms, int total_max_size,
                             const std::vector<int>& worker_cpu_cores) {
    if (initialized_.load()) {
        spdlog::warn("[ProcessPool] Already initialized");
        return true;
    }

    try {
        worker_cpu_cores_ = worker_cpu_cores.empty() ? ProcessCpuAffinity::current() : worker_cpu_cores;
        ProcessCpuAffinity::validate(worker_cpu_cores_);
    } catch (const std::exception& error) {
        spdlog::error("[ProcessPool] Invalid Worker CPU allocation: {}", error.what());
        return false;
    }

    // Reset the stop sign: shutdown() will reset shutdown_flag_=true to awaken the acquire waiter.
    // The project is reloading the shutdown() init() loop reconstruction pool, and if it's not cleared here, acquire_worker
    // You'll always see the shutdown_flag_=true and refuse to take it
    // (shutdown?)") - The root cause of the failure of the reloading of the task.
    shutdown_flag_.store(false);
    idle_timeout_ms_ = std::max(0, idle_timeout_ms);

    // must be set before fork comes out of any worker: otherwise the worker crashes next time the parent process
    // write will receive SIGPIPE, the default action is to terminate the entire daemon -- a worker died.
    // You're going to take Damon with you. The child process is going through fork to inherit this dispossession.
    ignore_sigpipe();

    script_dir_ = script_dir;
    zenoh_config_json_ = zenoh_config_json;
    // Workers with explicit daemon connections are internal execution processes,
    // not independent LAN discovery nodes. Re-forking a cancelled worker must
    // not pay the peer discovery sleep on every RPC (signal-subscription readiness has its own wait).
    try {
        auto worker_config = nlohmann::json::parse(zenoh_config_json_);
        if (worker_config.contains("connect") && worker_config["connect"].contains("endpoints") &&
            worker_config["connect"]["endpoints"].is_array() && !worker_config["connect"]["endpoints"].empty()) {
            worker_config["scouting"]["multicast"]["enabled"] = false;
            // Workers have an explicit route to their owner daemon. Gossiping
            // independently discovers peers but does not improve that route;
            // leave inter-node discovery to the daemon's Zenoh session.
            worker_config["scouting"]["gossip"]["enabled"] = false;
            worker_config["scouting"]["delay"] = 0;
            zenoh_config_json_ = worker_config.dump();
        }
    } catch (const std::exception& e) {
        spdlog::warn("[ProcessPool] Cannot normalize Worker Zenoh config: {}", e.what());
    }

    // Read the size of the pool from the environment variable (the global default). R2R_PROCESS_POOL_SIZE is the term "fixed pool":
    // baseline=max= values are not extended (overwhelm dynamic mode).
    const char* env_size = std::getenv("R2R_PROCESS_POOL_SIZE");
    if (env_size) {
        try {
            pool_size = std::stoi(env_size);
            max_size = pool_size;  // Forced stationary pool for environmental variables
        } catch (...) {}
    }

    if (pool_size <= 0 || pool_size > 32) {
        spdlog::warn("[ProcessPool] Invalid pool_size={}, using default 4", pool_size);
        pool_size = 4;
    }
    // max_size syntax: 0 or <=baseline → fixed pool (max=baseline, not extended);
    // >baseline → dynamic upper limit. The upper limit is also subject to the hard top of 32.
    if (max_size < pool_size) max_size = pool_size;
    if (max_size > 32) max_size = 32;
    const bool dynamic = (max_size > pool_size);
    total_max_size_ = total_max_size > 0 ? std::min(total_max_size, 32) : max_size;

    // Construct a start-up plan. Each = has a named environmental drum and its baseline/max.
    //   Number of fork at baseline = start-up; ceiling for max = expansion when running.
    //   environments empty single default barrel (baseline=pool_size, max=max_size).
    //   Non-empty named environment pool_size>0 is considered a "fixed barrel" (baseline=max=pool_size);
    //          pool_size==0 Dynamic (baseline=1, max= Global max_size);
    //          No default entry adds a default barrel.
    struct StartPlanItem {
        std::string name, worker_bin, venv_site, python_home, script_dir;
        int baseline = 0;
        int max = 0;
    };
    std::vector<StartPlanItem> plan;
    if (environments.empty()) {
        plan.push_back({"", "", "", "", "", pool_size, max_size});
    } else {
        bool has_default = false;
        std::set<std::string> names;
        for (const auto& e : environments) {
            if (!names.insert(e.name).second || e.pool_size < 0 || e.pool_size > 32) {
                spdlog::error("[ProcessPool] Duplicate environment or invalid pool_size: {}", e.name);
                return false;
            }
            if (e.name.empty()) has_default = true;
            int b, m;
            if (e.on_demand) {
                b = 0; m = total_max_size_;
            } else if (e.pool_size > 0) {
                b = m = e.pool_size;              // Named Environment Visible Setup → Fixed Drum
            } else {
                b = dynamic ? 1 : pool_size;      // Dynamic baseline 1, otherwise fixed to global values
                m = max_size;                     // Maximum global max
            }
            // Name the environment with its own primitive_dir as script_dir.
            plan.push_back({e.name, e.python_worker_bin, e.venv_site, e.python_home,
                            e.primitive_dir, b, m});
        }
        if (!has_default) {
            plan.push_back({"", "", "", "", "", pool_size, max_size});
        }
    }

    // Registered env_runtimes_/env_max_ and empty barrels, counting the sum of baseline (initial number of fork) and max
    // The sum (cancel tables are allocated according to max pre-allocation, with a slot reserved for the worker which is extended while running).
    // The non-existent environment is still registered (0 worker drums), resulting in acquire clearly reporting errors rather than demoting them silently.
    size_t total_baseline = 0;
    size_t total_max = 0;
    for (auto& item : plan) {
        if (!item.worker_bin.empty() && ::access(item.worker_bin.c_str(), X_OK) != 0) {
            spdlog::warn("[ProcessPool] 环境 '{}' worker 可执行体不可执行，登记为 0-worker 桶: {}",
                         item.name.empty() ? "(default)" : item.name, item.worker_bin);
            item.baseline = 0;
            item.max = 0;
        }
        total_baseline += static_cast<size_t>(item.baseline);
        total_max += static_cast<size_t>(item.max);
    }

    if (total_max == 0) {
        spdlog::error("[ProcessPool] 启动计划无任何可启动 worker");
        return false;
    }

    if (total_baseline > static_cast<size_t>(total_max_size_)) {
        spdlog::error("[ProcessPool] Baselines {} exceed node-wide limit {}", total_baseline, total_max_size_);
        return false;
    }
    total_max = std::min(total_max, static_cast<size_t>(total_max_size_));
    for (const auto& item : plan) {
        env_runtimes_[item.name] =
            EnvRuntime{item.worker_bin, item.venv_site, item.python_home, item.script_dir};
        env_max_[item.name] = item.max;
        env_baseline_[item.name] = item.baseline;
        pending_spawn_[item.name] = 0;
        idle_by_env_[item.name];  // Ensure that empty barrels exist for acquire to determine (not operator[] side effects)
    }

    spdlog::info("[ProcessPool] Initializing {} baseline workers (max {}) across {} bucket(s){}",
                 total_baseline, total_max, plan.size(),
                 dynamic ? " [动态扩容]" : " [固定池]");

    // Cancel the signboard must be established before fork/exec shm and ** pre-allocation by max** - run-time
    // The extended worker directly uses reserved slots without the need to rebuild the shm (cancel_table_, etc., does not support the expansion).
    if (!cancel_table_.init(total_max)) {
        spdlog::error("[ProcessPool] 取消标志表分配失败");
        return false;
    }
    const std::string cancel_shm = cancel_table_.shm_name();
    const size_t cancel_count = total_max;

    // worker_id pool: presses into [0, total_max). Initial fork removes several of them, leaving the rest for operation expansion.
    // worker_id is also the index for cancel tables, so < total_max (cancel table capacity) is required.
    while (!free_worker_ids_.empty()) free_worker_ids_.pop();
    for (int i = 0; i < static_cast<int>(total_max); ++i) free_worker_ids_.push(i);

    // The time-diversion channel is usually built by TimeManager with R2RContext first; this is the bottom of the box to make sure and to name a section.
    // Nor is it fatal to build it: Worker attach's time has deteriorated to an uncorrected system clock (consistent with the old behavior).
    WorkerTimeChannel::instance().init();
    const std::string time_shm = WorkerTimeChannel::instance().shm_name();

    // Starts a baseline workers. worker_id takes it from the order of free_worker_ids_ (former baseline),
    // The rest of the id remain in the pool for operation expansion. Default environment activation failed with = fatality and non-default =warn skips.
    // This part is still in the daemon single-line start-up phase, fork; amplified path (multi-line) async-signal-safe
    // The same start() (modified).
    for (const auto& item : plan) {
        const bool is_default = item.name.empty();
        // worker to name the environment is --script-dir to use the primitive directory of its own environment.
        // worker 's sys.path, which allows import to be used only in the primitive of the environment; default environment (script_dir empty)
        // Still using global script_dir_, in line with old behavior.
        const std::string& worker_script_dir =
            item.script_dir.empty() ? script_dir : item.script_dir;
        for (int i = 0; i < item.baseline; ++i) {
            int wid = free_worker_ids_.front();
            free_worker_ids_.pop();
            auto worker = std::make_unique<PythonWorkerProcess>();
            worker->environment = item.name;
            if (!worker->start(worker_script_dir, wid, zenoh_config_json_,
                               cancel_shm, static_cast<size_t>(wid), cancel_count, time_shm,
                               item.worker_bin, item.venv_site, item.python_home, worker_cpu_cores_)) {
                if (is_default) {
                    spdlog::error("[ProcessPool] 默认环境 worker {} 启动失败（致命）", wid);
                    shutdown();
                    return false;
                }
                // Non-default failed: Skipped worker, returned to id.
                spdlog::warn("[ProcessPool] 环境 '{}' worker {} 启动失败，跳过", item.name, wid);
                free_worker_ids_.push(wid);
                continue;
            }
            idle_by_env_[item.name].push(worker.get());
            workers_.push_back(std::move(worker));
        }
    }

    initialized_.store(true);
    maintain_thread_ = std::thread([this] { maintain_loop(); });
    spdlog::info("[ProcessPool] Initialized successfully ({} workers alive, {} id slots reserved for scaling)",
                 workers_.size(), free_worker_ids_.size());
    return true;
}

void PythonProcessPool::shutdown() {
    if (!initialized_.load() && workers_.empty() && !cancel_table_.is_initialized()) return;

    spdlog::info("[ProcessPool] Shutting down...");
    shutdown_flag_.store(true);
    idle_cv_.notify_all();
    // Stop maintaining the thread: it'll take pool_mutex_ to change the workers_, and it's probably still in fork, and the unlocked trail below can't go with it.
    { std::lock_guard<std::mutex> g(maintain_mu_); }
    maintain_cv_.notify_all();
    if (maintain_thread_.joinable()) maintain_thread_.join();
    std::unique_lock<std::shared_mutex> lifecycle_lock(lifecycle_mutex_);

    // Wake up all waiting threads
    idle_cv_.notify_all();

    // Stop all workers - two stages, avoid 2N seconds of serial waiting.
    //
    // stop(), with maximum 2 seconds, and N=4, with worst 8 seconds; and between worker
    // This could have been done in parallel.
    // Share the same 2 second budget, the worst 2 second.
    //
    // Do not hold pool_mutex_: These calls change only the worker's own state, do not move the workers_ container,
    // acquire_worker's waiters will be blocked instead.

    // Phase 1: Disable all pipes and allow read() to return to EOF immediately
    for (auto& worker : workers_) {
        worker->request_stop();
    }

    // Phase 2: Shared 2 second budget round of consultations for recovery
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    for (auto& worker : workers_) {
        while (!worker->try_reap()) {
            if (std::chrono::steady_clock::now() >= deadline) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }

    // Phase III: Super-budget killings.
    for (auto& worker : workers_) {
        if (!worker->try_reap()) {
            worker->force_kill_and_reap();
        }
    }

    // The container has to be emptied with a lock: acquire_worker's waiting word will run through the workers_, and it'll be a long time before it can be emptied.
    // Unlocked clear() can cause the anecdotal to fail.
    {
        std::lock_guard<std::mutex> lock(pool_mutex_);
        workers_.clear();
        idle_by_env_.clear();
        // The dynamic build-up was removed for the next re-establishment of the init project from the clean state.
        env_max_.clear();
        env_runtimes_.clear();
        primitive_to_workers_.clear();
        env_baseline_.clear();
        pending_spawn_.clear();
        while (!free_worker_ids_.empty()) free_worker_ids_.pop();
    }

    cancel_table_.shutdown();
    initialized_.store(false);
    spdlog::info("[ProcessPool] Shutdown complete");
}

int PythonProcessPool::allocate_worker_id_locked() {
    if (free_worker_ids_.empty()) return -1;  // Not to happen: alive+pending<max was sentenced before the extension
    int id = free_worker_ids_.front();
    free_worker_ids_.pop();
    return id;
}

void PythonProcessPool::free_worker_id_locked(int id) {
    if (id >= 0) free_worker_ids_.push(id);
}

void PythonProcessPool::maintain_loop() {
    // Worker refork: Worker who died during his free time does not appear on any execution path.
    // acquire tasks can only ensure that they are not sent wrongly and that the pool is not restored to full capacity. Permanent tasks are restarted (Job level)
    // Need the pool to recover when no one's picking up the worker, so here's a time check.
    while (!shutdown_flag_.load()) {
        {
            std::unique_lock<std::mutex> g(maintain_mu_);
            maintain_cv_.wait_for(g, std::chrono::seconds(1), [this] { return shutdown_flag_.load(); });
        }
        if (shutdown_flag_.load()) break;

        std::unique_lock<std::mutex> lock(pool_mutex_);
        std::vector<std::string> envs;
        for (const auto& kv : env_baseline_) envs.push_back(kv.first);
        for (const auto& env : envs) {
            // 1. Dead worker Out of Free Queue (busy is handled by the execution path)
            auto& idle = idle_by_env_[env];
            std::queue<PythonWorkerProcess*> keep;
            while (!idle.empty()) {
                PythonWorkerProcess* w = idle.front(); idle.pop();
                if (probe_alive_locked(w)) keep.push(w);
                else discard_dead_worker_locked(w, "空闲时已退出");
            }
            idle.swap(keep);
            // 2. Fill fork to baseline (ex-lock fork, try_spawn to unlock/relock)
            while (!shutdown_flag_.load()) {
                int base = env_baseline_.count(env) ? env_baseline_[env] : 0;
                int alive = alive_worker_count_in_env_locked(env);
                int pending = pending_spawn_.count(env) ? pending_spawn_[env] : 0;
                if (alive + pending >= base || !can_spawn_worker_locked(env)) break;
                spdlog::warn("[ProcessPool] 环境 '{}' 存活 {} < 基线 {}，补 fork",
                             env.empty() ? "(default)" : env, alive, base);
                if (!try_spawn_worker_unlocked(lock, env)) break;  // We'll try the next one if we fail. Don't spin.
            }
        }
        // Reclaim the oldest surplus idle processes. Busy/resident workers are never candidates.
        // Keep their IDs reserved until the processes exit, so retirement and concurrent growth
        // together still obey the node-wide process budget.
        std::vector<std::unique_ptr<PythonWorkerProcess>> retiring;
        if (idle_timeout_ms_ > 0) {
            const auto now = std::chrono::steady_clock::now();
            for (const auto& env : envs) {
                int surplus = alive_worker_count_in_env_locked(env) - env_baseline_[env];
                auto& idle = idle_by_env_[env];
                std::vector<PythonWorkerProcess*> candidates;
                while (!idle.empty()) { candidates.push_back(idle.front()); idle.pop(); }
                std::stable_sort(candidates.begin(), candidates.end(), [](auto* a, auto* b) {
                    return a->idle_since < b->idle_since;
                });
                for (auto* worker : candidates) {
                    if (surplus <= 0 || now - worker->idle_since < std::chrono::milliseconds(idle_timeout_ms_)) {
                        idle.push(worker);
                        continue;
                    }
                    --surplus;
                    for (auto& binding : primitive_to_workers_) binding.second.erase(worker->worker_id);
                    auto it = std::find_if(workers_.begin(), workers_.end(),
                        [worker](const auto& p) { return p.get() == worker; });
                    retiring.push_back(std::move(*it));
                    workers_.erase(it);
                }
            }
        }
        lock.unlock();
        for (auto& worker : retiring) worker->request_stop();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        for (auto& worker : retiring) {
            while (!worker->try_reap() && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            if (!worker->try_reap()) worker->force_kill_and_reap();
        }
        lock.lock();
        for (auto& worker : retiring) {
            cancel_table_.clear(static_cast<size_t>(worker->worker_id));
            free_worker_id_locked(worker->worker_id);
            spdlog::info("[ProcessPool] Retired idle worker {} (env='{}')", worker->worker_id, worker->environment);
        }
        if (!retiring.empty()) idle_cv_.notify_all();
    }
}

void PythonProcessPool::add_native_environment(const std::string& name, const std::string& directory) {
    if(name.rfind(kNativeEnvironment,0)!=0)throw std::invalid_argument("expected a native environment");
    std::lock_guard<std::mutex> lock(pool_mutex_);
    if(env_runtimes_.count(name))throw std::runtime_error("native environment already registered: "+name);
    EnvRuntime runtime;
    runtime.python_worker_bin=native_worker_binary();runtime.script_dir=directory;
    env_runtimes_[name]=std::move(runtime);
    env_baseline_[name]=0;env_max_[name]=total_max_size_;
}

void PythonProcessPool::remove_native_environment(const std::string& name) {
    std::lock_guard<std::mutex> lock(pool_mutex_);
    if(name.rfind(kNativeEnvironment,0)!=0)return;
    for(const auto& environment:{name,name+"#scheduled"}) {
        if(alive_worker_count_in_env_locked(environment)!=0)continue;
        env_runtimes_.erase(environment);env_baseline_.erase(environment);env_max_.erase(environment);
    }
}

bool PythonProcessPool::can_spawn_worker_locked(const std::string& environment) const {
    auto cap = env_max_.find(environment);
    if (cap == env_max_.end()) return false;
    auto pending_it = pending_spawn_.find(environment);
    int pending = pending_it == pending_spawn_.end() ? 0 : pending_it->second;
    if (alive_worker_count_in_env_locked(environment) + pending >= cap->second) return false;
    // Reserve missing baselines in other environments; a hot bucket must not consume
    // the slots needed to replace another environment's crashed workers.
    size_t reserved = 0;
    for (const auto& base : env_baseline_) {
        if (base.first == environment) continue;
        auto it = pending_spawn_.find(base.first);
        int spawning = it == pending_spawn_.end() ? 0 : it->second;
        reserved += static_cast<size_t>(std::max(0, base.second -
            alive_worker_count_in_env_locked(base.first) - spawning));
    }
    if (environment.rfind(kNativeEnvironment, 0) == 0) reserved = 0;
    return free_worker_ids_.size() > reserved;
}

bool PythonProcessPool::probe_alive_locked(PythonWorkerProcess* worker) {
    // Caller pool_mutex_, worker has just been removed from the empty queue (not busy), which is unique to this line and access reaped security.
    // try_reap is WNOHANG, which does not block distribution; returns to true means that the subprocess has been withdrawn and recovered.
    if (!worker->is_alive()) return false;
    return !worker->try_reap();
}

void PythonProcessPool::discard_dead_worker_locked(PythonWorkerProcess* worker, const char* why) {
    // Dead workers move out of the pool and ** worker_id** (= bottom mark of cancel table) to free_worker_ids_,
    // fork re-uses the slot; if it is not returned, the id pool will be leaked one by one, followed by the extension report worker_id pool empty.
    // stop(): recovered returns directly, unrecovered (executed path to die but process is still in progress) and SIGKILL recovers.
    const int dead_id = worker->worker_id;
    cancel_table_.clear(static_cast<size_t>(dead_id));
    free_worker_id_locked(dead_id);
    for (auto& affinity : primitive_to_workers_) affinity.second.erase(dead_id);
    spdlog::warn("[ProcessPool] Worker {} (PID={}, env='{}') {}，移出池、归还 id",
                 dead_id, worker->pid, worker->environment, why);
    workers_.erase(std::remove_if(workers_.begin(), workers_.end(),
        [worker](const auto& entry) { return entry.get() == worker; }), workers_.end());
    spdlog::warn("[ProcessPool] 剩余存活 {}，空闲队列空时按需补 fork", alive_worker_count_locked());
    idle_cv_.notify_all();
}

bool PythonProcessPool::try_spawn_worker_unlocked(std::unique_lock<std::mutex>& lock,
                                                  const std::string& environment) {
    if (shutdown_flag_.load() || !can_spawn_worker_locked(environment)) return false;
    auto rt_it = env_runtimes_.find(environment);
    if (rt_it == env_runtimes_.end()) return false;
    const EnvRuntime rt = rt_it->second;  // Copy one. Unlock it and use it.

    int wid = allocate_worker_id_locked();
    if (wid < 0) {
        spdlog::warn("[ProcessPool] 扩容失败：worker_id 池空（env='{}'）", environment);
        return false;
    }
    // Other parameters required for fork (repeated in local, unlocked)
    const std::string cancel_shm = cancel_table_.shm_name();
    const size_t cancel_count = cancel_table_.slot_count();
    const std::string time_shm = WorkerTimeChannel::instance().shm_name();
    const std::string worker_script_dir = rt.script_dir.empty() ? script_dir_ : rt.script_dir;
    const std::string zc = zenoh_config_json_;
    const auto cpu_cores = worker_cpu_cores_;

    pending_spawn_[environment]++;   // You're in position, you're in excess of fork.

    // == sync, corrected by elderman == @elder_man
    lock.unlock();
    auto worker = std::make_unique<PythonWorkerProcess>();
    worker->environment = environment;
    bool ok = worker->start(worker_script_dir, wid, zc,
                            cancel_shm, static_cast<size_t>(wid), cancel_count, time_shm,
                            rt.python_worker_bin, rt.venv_site, rt.python_home, cpu_cores);
    lock.lock();
    // ♪ Relocking ♪

    pending_spawn_[environment]--;
    if (!ok) {
        free_worker_id_locked(wid);
        spdlog::warn("[ProcessPool] 扩容 fork 失败（env='{}', wid={}）", environment, wid);
        return false;
    }
    idle_by_env_[environment].push(worker.get());
    workers_.push_back(std::move(worker));
    spdlog::info("[ProcessPool] 动态扩容：env='{}' 新增 worker {}（当前该桶存活 {}）",
                 environment, wid, alive_worker_count_in_env_locked(environment));
    idle_cv_.notify_all();
    return true;
}

PythonWorkerProcess* PythonProcessPool::acquire_worker() {
    // You are entrusted with the implementation of the environment, the primitive of id is empty, and you are not married or bound.
    return acquire_worker("", "");
}

PythonWorkerProcess* PythonProcessPool::acquire_worker(const std::string& primitive_id) {
    // The default environment compatible load.
    return acquire_worker(primitive_id, "");
}

PythonWorkerProcess* PythonProcessPool::acquire_worker(const std::string& primitive_id,
                                                       const std::string& environment, const std::function<bool()>& cancelled, int keep_idle_workers) {
    std::unique_lock<std::mutex> lock(pool_mutex_);

    const std::string& env = environment;
    if (env_runtimes_.find(env) == env_runtimes_.end()) {
        spdlog::error("[ProcessPool] Primitive '{}' requested undefined environment '{}'", primitive_id, env);
        return nullptr;
    }

    // The empty queue of the barrel (fixed with a local reference, circumventing multiple operator[] and their potential insertion side effects).
    // env has ensured registration in env_runtimes_/idle_by_env_ (init with default drums).
    std::queue<PythonWorkerProcess*>& idle = idle_by_env_[env];
    int dead_candidates = 0;
    // Service-control calls use the default Python bucket, never a plugin bucket.
    const int bucket_keep_idle = env.rfind(kNativeEnvironment,0)==0 ? 0 : keep_idle_workers;

    while (true) {
        if (shutdown_flag_.load() || (cancelled && cancelled())) return nullptr;
        if(bucket_keep_idle>0 && !idle.empty() && idle.size()<=size_t(bucket_keep_idle)) {
            if(can_spawn_worker_locked(env)) {
                if(!try_spawn_worker_unlocked(lock,env))return nullptr;
            } else idle_cv_.wait_for(lock,std::chrono::milliseconds(50));
            continue;
        }
        // Dynamic amplification: If there is no free time for worker, the barrel survival (including busy) + is not reaching the maximum number of fork.
        // Wait as long as necessary fork a new worker, rather than an unlimited queue. This eliminates the "Short-Short-Short-Step > pool"
        // If you have reached the upper limit, you can reach the wait below.
        //
        // alive+pending < env_max: alive was found to be a surviving busy (including running a permanent step)
        // worker, pending is a fork that has been activated but not yet entered the pool - plus the two ensure multiple acquire
        // The total number of fork does not exceed env_max (not exceeding the amount) when free time is also found.
        if (idle.empty()) {
            if (env_max_.at(env) == 0) return nullptr;
            // Native package buckets borrow idle slots, including a Python baseline,
            // and give them back on demand. Busy Workers are never displaced.
            if (free_worker_ids_.empty()) {
                PythonWorkerProcess* victim = nullptr;
                for (const auto& candidate : workers_) {
                    if (candidate->environment == env || candidate->busy.load()) continue;
                    if (candidate->environment.empty() && keep_idle_workers>0 &&
                        idle_by_env_[""].size()<=size_t(keep_idle_workers)) continue;
                    if (env.rfind(kNativeEnvironment, 0) != 0 &&
                        candidate->environment.rfind(kNativeEnvironment, 0) != 0) continue;
                    victim = candidate.get(); break;
                }
                if (victim) {
                    auto& queue = idle_by_env_[victim->environment];
                    std::queue<PythonWorkerProcess*> kept;
                    while (!queue.empty()) { auto* item=queue.front(); queue.pop(); if(item!=victim) kept.push(item); }
                    queue.swap(kept);
                    // Hold the slot until the old process exits, but let other
                    // requests use the pool while the idle module cleans up.
                    const int id = victim->worker_id;
                    for (auto& binding : primitive_to_workers_) binding.second.erase(id);
                    auto entry = std::find_if(workers_.begin(), workers_.end(),
                        [victim](const auto& worker) { return worker.get() == victim; });
                    auto retiring = std::move(*entry);
                    workers_.erase(entry);
                    lock.unlock();
                    retiring->stop();
                    lock.lock();
                    cancel_table_.clear(static_cast<size_t>(id));
                    free_worker_id_locked(id);
                    idle_cv_.notify_all();
                }
            }
            if (can_spawn_worker_locked(env)) {
                if (!try_spawn_worker_unlocked(lock, env)) return nullptr;
                continue;
            }
            idle_cv_.wait_for(lock, std::chrono::milliseconds(50));
            continue;
        }

        // 1. Proximity of primitive and: pre-used drums that have been initially used in the primitive; or, e.g., primitive_id.
        if (!primitive_id.empty()) {
            auto it = primitive_to_workers_.find(primitive_id);
            if (it != primitive_to_workers_.end() && !it->second.empty()) {
                const std::set<int>& initialized_workers = it->second;

                std::queue<PythonWorkerProcess*> temp_queue;
                PythonWorkerProcess* preferred_worker = nullptr;

                while (!idle.empty()) {
                    PythonWorkerProcess* w = idle.front();
                    idle.pop();
                    if (!probe_alive_locked(w)) {   // Dead when free: Move out of the pool, not back in line
                        discard_dead_worker_locked(w, "空闲时已退出");
                        ++dead_candidates;
                        continue;
                    }
                    if (initialized_workers.count(w->worker_id) > 0) {
                        preferred_worker = w;
                        break;
                    }
                    temp_queue.push(w);
                }
                while (!temp_queue.empty()) {
                    idle.push(temp_queue.front());
                    temp_queue.pop();
                }

                if (preferred_worker) {
                    if(idle.size()<size_t(std::max(0,bucket_keep_idle))) {
                        idle.push(preferred_worker);continue;
                    }
                    preferred_worker->busy.store(true);
                    spdlog::info("[ProcessPool] 复用 Worker {} (已初始化 {}, env={})",
                                preferred_worker->worker_id, primitive_id,
                                env.empty() ? "(default)" : env);
                    return preferred_worker;
                }
            }
        }

        // Probing the preferred set may have removed every idle worker.
        if (idle.empty()) {
            if (dead_candidates >= 3) return nullptr;
            continue;
        }
        // 2. barrel free of any charge worker
        PythonWorkerProcess* worker = idle.front();
        idle.pop();

        if (!probe_alive_locked(worker)) {
            // worker (Crashed / killed /OOM) alive, which died in free time, remains the true - only the execution path and recovery.
            // false. Without a pre-departure expedition, it will be sent to make the next task fail. Move out here and return it.
            // id, back to the top of the cycle: The survival figure is below the ceiling and idle will fill the fork (refork) as needed when available.
            discard_dead_worker_locked(worker, "空闲时已退出");
            if (++dead_candidates >= 3) return nullptr;
            continue;
        }

        if(idle.size()<size_t(std::max(0,bucket_keep_idle))) {
            idle.push(worker);continue;
        }
        worker->busy.store(true);
        return worker;
    }
}

void PythonProcessPool::release_worker(PythonWorkerProcess* worker) {
    std::lock_guard<std::mutex> lock(pool_mutex_);
    worker->busy.store(false);
    worker->idle_since = std::chrono::steady_clock::now();
    worker->current_session_id.clear();
    worker->current_step_id.clear();
    worker->cancel_requested.store(false);
    worker->force_kill.store(false);
    cancel_table_.clear(static_cast<size_t>(worker->worker_id));

    // The dead worker is no longer on the team.
    //
    // If not, it will be re-issued indefinitely: execute() will find !is_alive(), immediately.
    // Back to "Worker is dead" and again to release_worker -- back in line. Worse yet,
    // It's "failed": dead worker returns immediately, alive worker is going to finish the real job, and it's not going to be easy.
    // So dead worker would be disproportionately drawn over and over again, forming a quick failure spin.
    const bool alive = worker->is_alive();
    if (alive) {
        // Place the worker’s own environmental drum. The drum is registered at init, directly indexed.
        idle_by_env_[worker->environment].push(worker);
    } else {
        // Dead worker removes the empty pool and ** returns its worker_id** (index of = cancel table) to
        // free_worker_ids_ - for dynamic expansion and replicating of the slot. cancel table tops clear, new
        // worker returns the same id slot clean. Reaped dead objects are erased
        // under the pool lock; lifecycle gate prevents concurrent shutdown.
        discard_dead_worker_locked(worker, "执行中已死");
    }

    if (alive) {
        idle_cv_.notify_all();
    } else {
        // Use note_all: If this is the last one to survive, all waiters need it.
        // Wake up again and fail to return. notify_one will only release one and the rest will be permanently blocked.
        idle_cv_.notify_all();
    }
}

bool PythonProcessPool::cancel_step(const std::string& session_id, const std::string& step_id) {
    std::lock_guard<std::mutex> lock(pool_mutex_);
    for (const auto& w : workers_) {
        if (w->busy.load() && w->current_session_id == session_id &&
            w->current_step_id == step_id) {
            cancel_table_.request_cancel(static_cast<size_t>(w->worker_id));
            w->cancel_requested.store(true);
            spdlog::info("[ProcessPool] 已请求取消步骤 {}/{} (Worker {} PID={})",
                         session_id, step_id, w->worker_id, w->pid);
            return true;
        }
    }
    return false;
}

int PythonProcessPool::running_count(const std::string& session_id) const {
    std::lock_guard<std::mutex> lock(pool_mutex_);
    int n = 0;
    for (const auto& w : workers_)
        if (w->busy.load() && w->current_session_id == session_id) ++n;
    return n;
}

int PythonProcessPool::cancel_session(const std::string& session_id) {
    std::lock_guard<std::mutex> lock(pool_mutex_);
    int count = 0;
    for (const auto& w : workers_) {
        if (w->busy.load() && w->current_session_id == session_id) {
            cancel_table_.request_cancel(static_cast<size_t>(w->worker_id));
            w->cancel_requested.store(true);
            spdlog::info("[ProcessPool] 已请求取消步骤 {}/{} (Worker {})",
                         session_id, w->current_step_id, w->worker_id);
            ++count;
        }
    }
    return count;
}

void PythonProcessPool::set_cancel_kill_timeout_ms(int ms) {
    cancel_kill_timeout_ms_.store(std::max(ms, 100));
}

int PythonProcessPool::escalate_cancels(bool include_fresh, const std::string& session_id) {
    std::lock_guard<std::mutex> lock(pool_mutex_);
    int count = 0;
    for (const auto& w : workers_) {
        if (!w->busy.load()) continue;
        if (!session_id.empty() && w->current_session_id != session_id) continue;
        const bool cleaning = w->cancel_requested.load();
        // --force only extends to internal calls such as Worker; describe/preload that are not included in the column.
        if (cleaning || (include_fresh && !w->current_session_id.empty())) {
            w->force_kill.store(true);
            if (cleaning) ++count;
            spdlog::warn("[ProcessPool] 升级取消：Worker {} (PID={}) {}/{} 将被立即强杀",
                         w->worker_id, w->pid, w->current_session_id, w->current_step_id);
        }
    }
    return count;
}

bool PythonProcessPool::send_task(PythonWorkerProcess* worker, const PythonTaskRequest& req) {
    nlohmann::json j;
    j["primitive_id"] = req.primitive_id;
    j["params_json"] = req.params_json;

    // Add session_id and step_id (for signal routers)
    if (!req.session_id.empty()) {
        j["session_id"] = req.session_id;
    }
    if (!req.step_id.empty()) {
        j["step_id"] = req.step_id;
    }

    // Add sstream_context (if it exists)
    if (!req.stream_context.is_null() && !req.stream_context.empty()) {
        j["stream_context"] = req.stream_context;
    }

    // Add init_config (if present)
    if (!req.init_config.is_null()) {
        j["init_config"] = req.init_config;
    }

    // Add CPU amity (if specified)
    if (!req.cpu_cores.empty()) {
        j["cpu_cores"] = req.cpu_cores;
    }
    if (!req.cpu_exclude.empty()) {
        j["cpu_exclude"] = req.cpu_exclude;
    }

    WorkerPipeMessage msg;
    msg.header = j;
    // blob goes down with the frame. Only JSON, blob can't reach the original Python.
    // (execute_local_blocking 's multi-processal branch directly discards input_blobs).
    msg.blobs = req.input_blobs;

    std::string err;
    if (!write_pipe_message(worker->pipe_to_worker[1], msg, &err, [this, &req] { return shutdown_flag_.load() || (req.cancelled && req.cancelled()) ||
                                                                         (req.hard_stop && req.hard_stop()); })) {
        spdlog::error("[ProcessPool] 向 Worker PID={} 写任务帧失败: {}", worker->pid, err);
        mark_worker_dead(worker);
        return false;
    }

    if (!req.input_blobs.empty()) {
        size_t total = 0;
        for (const auto& b : req.input_blobs) total += b.data.size();
        spdlog::debug("[ProcessPool] 已向 Worker PID={} 下发 {} 个 blob（共 {} 字节）",
                      worker->pid, req.input_blobs.size(), total);
    }

    return true;
}

PythonTaskResult PythonProcessPool::receive_result(PythonWorkerProcess* worker, const std::function<bool()>& cancelled,
                                                   const std::function<bool()>& hard_stop) {
    PythonTaskResult result;
    result.success = false;
    result.message = "Failed to receive result";

    WorkerPipeMessage msg;
    std::string err;
    // Remove two categories (see PythonTaskRequest):
    //   The collaboration was cancelled: after setting up the shm slot, he waited for the primitive to return to himself, and more than cancel_kill_timeout was forced to kill.
    //     The clean-up after the is_cancelled() cannot be interrupted by a short time--
    //     100ms was previously fixed to check that the languages in which >=100ms was separated were killed in writing (b7 contest).
    //   RPC cut-off: The caller has given up and the 100ms grace has been forced to kill.
    // The suspension and upgrade were cancelled (renewed cancel / cancel --force) and killed immediately.
    using Clock = std::chrono::steady_clock;
    auto cancel_seen_at = Clock::time_point::max();
    bool hard = false;
    std::string kill_reason;
    auto should_stop = [&]() {
        if (shutdown_flag_.load()) { kill_reason = "daemon 停机"; return true; }
        if (worker->force_kill.load()) { kill_reason = "升级取消（再次 cancel 或 --force）"; return true; }
        const bool soft_now = cancelled && cancelled();
        const bool hard_now = hard_stop && hard_stop();
        if (!soft_now && !hard_now) return false;
        const auto now = Clock::now();
        if (cancel_seen_at == Clock::time_point::max()) {
            cancel_table_.request_cancel(static_cast<size_t>(worker->worker_id));
            worker->cancel_requested.store(true);
            cancel_seen_at = now;
        }
        hard = hard || hard_now;
        const auto budget = hard ? std::chrono::milliseconds(100)
                                 : std::chrono::milliseconds(cancel_kill_timeout_ms_.load());
        if (now < cancel_seen_at + budget) return false;
        kill_reason = hard ? "RPC 截止后 100ms 未退出"
                           : "取消后 " + std::to_string(cancel_kill_timeout_ms_.load()) + "ms 未退出";
        return true;
    };
    if (!read_pipe_message(worker->pipe_from_worker[0], msg, &err, should_stop)) {
        // EOF is not normal in here: we just sent out a task, we're waiting for an answer, we're closing the end.
        // The only thing that can happen is that worker crashed.
        if (err == "cancelled") {
            result.killed = true;
            result.message = "强制终止: " + kill_reason;
            spdlog::warn("[ProcessPool] Worker {} (PID={}) {}/{} {}，强杀", worker->worker_id, worker->pid,
                         worker->current_session_id, worker->current_step_id, kill_reason);
        } else {
            result.message = (err == "EOF") ? "Worker pipe closed (worker crashed?)"
                                            : "读结果帧失败: " + err;
        }
        mark_worker_dead(worker);
        return result;
    }

    const nlohmann::json& j = msg.header;
    result.success = j.value("success", false);
    result.message = j.value("message", "");
    result.exit_code = j.value("exit_code", 0);
    result.data = j.value("data", nlohmann::json::object());
    result.checkpoint = j.value("checkpoint", nlohmann::json());
    result.execution_ms = j.value("execution_ms", 0.0);
    result.blobs = std::move(msg.blobs);

    if (!result.blobs.empty()) {
        spdlog::debug("[ProcessPool] 从 Worker PID={} 收到 {} 个返回 blob", worker->pid,
                      result.blobs.size());
    }

    return result;
}

void PythonProcessPool::mark_worker_dead(PythonWorkerProcess* worker) {
    worker->alive.store(false);
    spdlog::error("[ProcessPool] Worker PID={} marked as dead", worker->pid);

    // Recycle immediately, otherwise the collapse of the worker would have been a zombie process until shutdown().
    // Call point (send_task/receive_result) does not hold pool_mutex_, but at this time it should worker
    // In busy status, not in idle queues, this line is unique, so access to reaped is secure.
    //
    // The failure of the pipeline to read and write indicates that the subprocess has been withdrawn and try_reap() is usually successful once;
    // The failure means that the process is still going on (e.g. the card is dead but the pipe is broken), directly to SIGKILL, without waiting -
    // This is on the execute() call path, and can't block the distribution.
    worker->request_stop();
    if (!worker->try_reap()) {
        worker->force_kill_and_reap();
    }

    // release_worker reclaims this dead object/id. The next acquire replaces
    // it via the async-signal-safe fork+exec path, including a fixed-size pool.
}

PythonTaskResult PythonProcessPool::execute(const PythonTaskRequest& req) {
    std::shared_lock<std::shared_mutex> lifecycle_lock(lifecycle_mutex_);
    if (!initialized_.load()) {
        PythonTaskResult result;
        result.success = false;
        result.message = "Process pool not initialized";
        return result;
    }

    // 1. Retrieving free workworker (named environmental partition by primitive declaration + native language in drums)
    const auto acquire_deadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(req.acquisition_timeout_ms);
    const auto any_cancel = [&req,acquire_deadline] {
        return (req.acquisition_timeout_ms>0 && std::chrono::steady_clock::now()>=acquire_deadline) || (req.cancelled && req.cancelled()) || (req.hard_stop && req.hard_stop());
    };
    auto environment=req.environment;
    if(environment.rfind(kNativeEnvironment,0)==0) {
        const auto params=nlohmann::json::parse(req.params_json.empty()?"{}":req.params_json);
        if(params.contains("__replica_policy")) {
            // Share the replica control plane; the business implementation remains a C ABI plugin.
            const auto scheduled=environment+"#scheduled";
            std::lock_guard<std::mutex> lock(pool_mutex_);
            const auto source=env_runtimes_.find(environment);
            if(source!=env_runtimes_.end() && !env_runtimes_.count(scheduled)) {
                EnvRuntime runtime;
                const auto base=env_runtimes_.find("");
                if(base!=env_runtimes_.end())runtime=base->second;
                runtime.script_dir=source->second.script_dir;
                env_runtimes_[scheduled]=std::move(runtime);
                env_baseline_[scheduled]=0;env_max_[scheduled]=total_max_size_;
            }
            environment=scheduled;
        }
    }
    PythonWorkerProcess* worker = acquire_worker(req.primitive_id, environment, any_cancel, req.keep_idle_workers);
    if (!worker) {
        PythonTaskResult result;
        result.success = false;
        result.message = "Failed to acquire Worker (cancelled, shutting down, unavailable environment or Worker startup failure)";
        result.not_started = true;
        return result;
    }

    // Record the steps currently carried and clear the last round of cancellation signs
    // Otherwise, the cancellation of the previous task will immediately terminate the new task.
    {
        std::lock_guard<std::mutex> lock(pool_mutex_);
        worker->current_session_id = req.session_id;
        worker->current_step_id = req.step_id;
        worker->cancel_requested.store(false);
        worker->force_kill.store(false);
        cancel_table_.clear(static_cast<size_t>(worker->worker_id));
    }

    // 2. Checking for workker ' s survival
    if (!worker->is_alive()) {
        release_worker(worker);
        PythonTaskResult result;
        result.success = false;
        result.message = "Worker is dead";
        return result;
    }

    // Cancellation may arrive while acquiring a Worker or assigning its slot.
    // Check again after the previous invocation's cancellation slot was cleared.
    if(any_cancel()) {
        release_worker(worker);
        PythonTaskResult result;result.not_started=true;
        result.message="Task cancelled before Worker dispatch";return result;
    }
    // 3. Send Job
    if (!send_task(worker, req)) {
        release_worker(worker);
        PythonTaskResult result;
        result.success = false;
        result.message = "Failed to send task to worker";
        return result;
    }

    // 4. acceptance result
    PythonTaskResult result = receive_result(worker, req.cancelled, req.hard_stop);
    if (result.success) {
        std::lock_guard<std::mutex> lock(pool_mutex_);
        primitive_to_workers_[req.primitive_id].insert(worker->worker_id);
    }

    // 5. Release
    release_worker(worker);

    return result;
}

PythonTaskResult PythonProcessPool::describe(const std::string& primitive_id,
                                             const std::string& environment) {
    std::shared_lock<std::shared_mutex> lifecycle_lock(lifecycle_mutex_);
    PythonTaskResult result;
    result.success = false;

    if (!initialized_.load()) {
        result.message = "Process pool not initialized";
        return result;
    }

    // Route to environment corresponding barrel. Only sys.path in the worker named environment
    // Up, the default barrel will fail for import. environment will be empty for = default drums (reverse compatibility).
    PythonWorkerProcess* worker = acquire_worker(primitive_id, environment);
    if (!worker) {
        result.message = "Failed to acquire worker (shutdown?)";
        return result;
    }

    // Not registered current_session_id/step_id: The two fields are for targeted cancellation, but they are not for registration.
    // And describe is not a step, it can't be cancelled (a import).
    // But the mark is still to be cleared: if the last task is cancelled, the mark will make this import
    // is_cancelled() misreported during this period - the primitive 's modular-level code or __init__ may check it.
    {
        std::lock_guard<std::mutex> lock(pool_mutex_);
        cancel_table_.clear(static_cast<size_t>(worker->worker_id));
    }

    if (!worker->is_alive()) {
        release_worker(worker);
        result.message = "Worker is dead";
        return result;
    }

    nlohmann::json j;
    j["request"] = "describe";
    j["primitive_id"] = primitive_id;

    WorkerPipeMessage msg;
    msg.header = j;

    std::string err;
    if (!write_pipe_message(worker->pipe_to_worker[1], msg, &err, [this] { return shutdown_flag_.load(); })) {
        spdlog::error("[ProcessPool] 向 Worker PID={} 写 describe 帧失败: {}", worker->pid, err);
        mark_worker_dead(worker);
        release_worker(worker);
        result.message = "Failed to send describe request";
        return result;
    }

    result = receive_result(worker);
    release_worker(worker);
    return result;
}

PythonTaskResult PythonProcessPool::preload_primitive(const std::string& primitive_id,
                                                      const nlohmann::json& init_config,
                                                      const std::string& environment,
                                                      const std::vector<int>& cpu_cores,
                                                      const std::vector<int>& cpu_exclude) {
    std::shared_lock<std::shared_mutex> lifecycle_lock(lifecycle_mutex_);
    PythonTaskResult result;
    result.success = false;

    if (!initialized_.load()) {
        result.message = "Process pool not initialized";
        return result;
    }

    // Priority is given to worker (if loaded, directly returned successfully).
    // The preloading of the environmental drums that are to be dropped in the primitive is not possible, otherwise the preloading example and the subsequent execute are distributed to different drums in vain.
    PythonWorkerProcess* worker = acquire_worker(primitive_id, environment);
    if (!worker) {
        result.message = "Failed to acquire worker (shutdown or no alive workers)";
        return result;
    }

    // Clear removed sign(s) (like describe logic)
    {
        std::lock_guard<std::mutex> lock(pool_mutex_);
        cancel_table_.clear(static_cast<size_t>(worker->worker_id));
    }

    if (!worker->is_alive()) {
        release_worker(worker);
        result.message = "Worker is dead";
        return result;
    }

    // Construct preload request
    nlohmann::json j;
    j["request"] = "preload";
    j["primitive_id"] = primitive_id;
    j["init_config"] = init_config;
    j["cpu_cores"] = cpu_cores;
    j["cpu_exclude"] = cpu_exclude;

    WorkerPipeMessage msg;
    msg.header = j;

    std::string err;
    if (!write_pipe_message(worker->pipe_to_worker[1], msg, &err, [this] { return shutdown_flag_.load(); })) {
        spdlog::error("[ProcessPool] 向 Worker PID={} 写 preload 帧失败: {}", worker->pid, err);
        mark_worker_dead(worker);
        release_worker(worker);
        result.message = "Failed to send preload request";
        return result;
    }

    // Receive preload results
    result = receive_result(worker);

    // If preload is successful, record that worker has initialized the primitive
    if (result.success) {
        std::lock_guard<std::mutex> lock(pool_mutex_);
        primitive_to_workers_[primitive_id].insert(worker->worker_id);
        spdlog::info("[ProcessPool] Worker {} 已预加载原语 {} (耗时: {:.2f}s)",
                     worker->worker_id, primitive_id,
                     result.data.contains("elapsed") ? result.data["elapsed"].get<double>() : 0.0);
    } else {
        spdlog::warn("[ProcessPool] Worker {} 预加载原语 {} 失败: {}",
                     worker->worker_id, primitive_id, result.message);
    }

    release_worker(worker);
    return result;
}

int PythonProcessPool::clear_all_instances() {
    std::unique_lock<std::shared_mutex> lifecycle_lock(lifecycle_mutex_, std::try_to_lock);
    if (!lifecycle_lock.owns_lock()) return -1;  // Never interrupt active execution/preload/describe.
    if (!initialized_.load() || shutdown_flag_.load()) return -1;
    std::vector<PythonWorkerProcess*> reserved;
    {
        std::lock_guard<std::mutex> lock(pool_mutex_);
        for (auto& entry : idle_by_env_) {
            auto& idle = entry.second;
            while (!idle.empty()) {
                auto* worker = idle.front(); idle.pop();
                if (!probe_alive_locked(worker)) {
                    discard_dead_worker_locked(worker, "cache clear found exited worker");
                    continue;
                }
                worker->busy.store(true);
                reserved.push_back(worker);
            }
        }
    }
    int cleared = 0;
    bool failed = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    auto stop = [&] { return shutdown_flag_.load() || std::chrono::steady_clock::now() >= deadline; };
    for (auto* worker : reserved) {
        WorkerPipeMessage request, response;
        request.header = {{"request", "clear_instances"}};
        std::string error;
        if (!write_pipe_message(worker->pipe_to_worker[1], request, &error, stop) ||
            !read_pipe_message(worker->pipe_from_worker[0], response, &error, stop)) {
            mark_worker_dead(worker);
            failed = true;
        } else if (response.header.value("success", false)) {
            ++cleared;
            std::lock_guard<std::mutex> lock(pool_mutex_);
            for (auto& binding : primitive_to_workers_) binding.second.erase(worker->worker_id);
        } else {
            failed = true;
        }
        release_worker(worker);
    }
    return failed ? -1 : cleared;
}

void PythonProcessPool::deliver_signal_to_worker(int worker_id,
                                                 const std::string& signal_name,
                                                 const nlohmann::json& data,
                                                 const nlohmann::json& metadata) {
    if (!initialized_.load()) {
        spdlog::warn("[ProcessPool] Pool not initialized, cannot deliver signal");
        return;
    }

    std::lock_guard<std::mutex> lock(pool_mutex_);

    // Find Target
    PythonWorkerProcess* target_worker = nullptr;
    for (auto& worker : workers_) {
        if (worker->worker_id == worker_id && worker->is_alive()) {
            target_worker = worker.get();
            break;
        }
    }

    if (!target_worker) {
        spdlog::error("[ProcessPool] Worker {} not found or not alive", worker_id);
        return;
    }

    // Construct signal delivery request
    nlohmann::json j;
    j["request"] = "deliver_signal";
    j["signal_name"] = signal_name;
    j["signal_data"] = data;
    j["signal_metadata"] = metadata;

    WorkerPipeMessage msg;
    msg.header = j;

    std::string err;
    if (!write_pipe_message(target_worker->pipe_to_worker[1], msg, &err)) {
        spdlog::error("[ProcessPool] Failed to deliver signal '{}' to Worker {}: {}",
                     signal_name, worker_id, err);
        return;
    }

    std::string uuid_str = metadata.value("signal_uuid", "unknown");
    spdlog::debug("[ProcessPool] Delivered signal '{}' to Worker {} (UUID: {})",
                 signal_name, worker_id, uuid_str.substr(0, 8));

    // The signal delivery is one-way, not waiting for a response.
}

int PythonProcessPool::alive_worker_count_locked() const {
    int count = 0;
    for (const auto& worker : workers_) {
        if (worker->is_alive()) ++count;
    }
    return count;
}

int PythonProcessPool::alive_worker_count() const {
    // Open version self-locking: shutdown() will clear() workers_, unlocked, trajectoriac.
    std::lock_guard<std::mutex> lock(pool_mutex_);
    return alive_worker_count_locked();
}

int PythonProcessPool::alive_worker_count_in_env_locked(const std::string& environment) const {
    int count = 0;
    for (const auto& worker : workers_) {
        if (worker->environment == environment && worker->is_alive()) ++count;
    }
    return count;
}

nlohmann::json PythonProcessPool::resource_workers() const {
    struct Row { int id, pid; bool busy; std::chrono::steady_clock::duration::rep assignment; std::string environment, session, step; };
    std::vector<Row> workers;
    {
        std::lock_guard<std::mutex> lock(pool_mutex_);
        workers.reserve(workers_.size());
        for (const auto& worker : workers_) {
            if (!worker || !worker->alive.load()) continue;
            workers.push_back({worker->worker_id, worker->pid, worker->busy.load(),
                worker->idle_since.time_since_epoch().count(), worker->environment, worker->current_session_id, worker->current_step_id});
        }
    }
    auto rows = nlohmann::json::array();
    for (const auto& worker : workers) rows.push_back({{"worker_id", worker.id}, {"pid", worker.pid},
        {"environment", worker.environment}, {"busy", worker.busy}, {"assignment", worker.assignment},
        {"session_id", worker.session}, {"step_id", worker.step}});
    return rows;
}
}
