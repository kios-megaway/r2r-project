// PoC Lever A — Signal Receiver
//
// Directly calls ShmSignalQueue in the production code (read-only, no changes), from a shared memory section
// wait a signal and print the payload received. Match with poc_emit.
//
// Find: When the emit end is compiled from a different Python ABI tool chain, it still receives a signal.
// And payload byte complete - proves that the POD layout of QueueHeader/SignalEntry is consistent across ABI.
//
// Exit codes: 0= receives and the content matches (if expected is granted); 1= does not receive / over time; 3= content does not match.
//
// Usage: poc_wait <session_id><signal_name><timeout_ms> [expected_payload]

#include "r2r/core/shm_signal_queue.hpp"

#include <cstdio>
#include <string>

using r2r::core::ShmSignalQueue;

int main(int argc, char** argv) {
    if (argc < 4) {
        std::fprintf(stderr, "用法: %s <session_id> <signal_name> <timeout_ms> [expected]\n", argv[0]);
        return 2;
    }
    const std::string session = argv[1];
    const std::string signal_name = argv[2];
    const int timeout_ms = std::atoi(argv[3]);
    const bool has_expected = (argc >= 5);
    const std::string expected = has_expected ? argv[4] : "";

    // create=false: The receiving side opens only the existing segment. If the transmitter is not created, this will fail -
    // This is one of the reasons for the failure of / to be reliable in counter-proofing cases (different session).
    ShmSignalQueue* q = ShmSignalQueue::open(session, ShmSignalQueue::DEFAULT_CAPACITY, false);
    if (!q) {
        std::fprintf(stderr, "[wait] 打开 shm 队列失败（段不存在？）: session=%s\n", session.c_str());
        return 1;
    }

    std::string data;
    bool ok = q->wait(signal_name, timeout_ms, &data);
    if (!ok) {
        std::printf("[wait] session=%s signal=%s TIMEOUT (%dms)\n",
                    session.c_str(), signal_name.c_str(), timeout_ms);
        q->close(false);
        return 1;
    }

    std::printf("[wait] session=%s signal=%s RECEIVED bytes=%zu payload=%s\n",
                session.c_str(), signal_name.c_str(), data.size(), data.c_str());

    int rc = 0;
    if (has_expected && data != expected) {
        std::printf("[wait] MISMATCH: expected=%s got=%s\n", expected.c_str(), data.c_str());
        rc = 3;
    }
    q->close(false);
    return rc;
}
