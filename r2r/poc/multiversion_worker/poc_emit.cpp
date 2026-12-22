// PoC Level A — Signal emitter
//
// Directly calls ShmSignalQueue in the production code (read-repeated, unmodified) and shares memory segments to name
// emit is a signal. Matches with poc_wait to prove "a ABI compiled process emit" signal.
// Another process by which ABI compiles can be wait to" - that is, POD-over-shm layout across Python ABI.
//
// Usage: poc_emit <session_id><signal_name><payload_json>

#include "r2r/core/shm_signal_queue.hpp"

#include <cstdio>
#include <string>

using r2r::core::ShmSignalQueue;

int main(int argc, char** argv) {
    if (argc < 4) {
        std::fprintf(stderr, "用法: %s <session_id> <signal_name> <payload>\n", argv[0]);
        return 2;
    }
    const std::string session = argv[1];
    const std::string signal_name = argv[2];
    const std::string payload = argv[3];

    // create=true: The launcher is responsible for the creation of the segment (e.g., open if existing)
    ShmSignalQueue* q = ShmSignalQueue::open(session, ShmSignalQueue::DEFAULT_CAPACITY, true);
    if (!q) {
        std::fprintf(stderr, "[emit] 打开/创建 shm 队列失败: session=%s\n", session.c_str());
        return 1;
    }

    bool ok = q->emit(signal_name, payload.data(), payload.size());
    std::printf("[emit] session=%s signal=%s bytes=%zu ok=%d\n",
                session.c_str(), signal_name.c_str(), payload.size(), ok ? 1 : 0);

    // No unlink: Allows the wait end to open the same section. The cleanup is given to organize scripts for the same shm_unlink.
    q->close(/*unlink=*/false);
    return ok ? 0 : 1;
}
