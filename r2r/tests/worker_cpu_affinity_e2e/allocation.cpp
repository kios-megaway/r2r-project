#include <r2r/primitive.hpp>
#include <future>
#include <sched.h>
#include <unistd.h>

r2r::Json current_cpus() {
    cpu_set_t mask;
    if (sched_getaffinity(0, sizeof(mask), &mask) != 0)
        throw std::runtime_error("cannot read CPU affinity");
    auto cores = r2r::Json::array();
    for (int core = 0; core < CPU_SETSIZE; ++core)
        if (CPU_ISSET(core, &mask)) cores.push_back(core);
    return cores;
}

class Allocation final : public r2r::Primitive {
public:
    void setup() override { startup_ = current_cpus(); }
    r2r::Result serve(const r2r::Json&, r2r::InvocationContext&) override {
        auto background = std::async(std::launch::async, current_cpus);
        return r2r::Json{{"pid", getpid()}, {"setup", startup_}, {"serve", current_cpus()},
                         {"background", background.get()}};
    }
private:
    r2r::Json startup_;
};
R2R_EXPORT_PRIMITIVE(Allocation)
