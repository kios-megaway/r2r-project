#include "mock_engine.hpp"
#include <algorithm>
#include <new>

struct MockModel { unsigned seed; };

extern "C" MockModel* mock_model_open(const char* model_id, unsigned seed) {
    if (!model_id || model_id[0] == '\0') return nullptr;
    return new (std::nothrow) MockModel{seed};
}

extern "C" void mock_model_close(MockModel* model) { delete model; }

extern "C" int mock_model_infer(MockModel* model, const unsigned char* bytes,
                                std::size_t size, double threshold,
                                MockDetection* output, std::size_t capacity) {
    if (!model || !bytes || size == 0 || !output || threshold < 0 || threshold > 1) return -1;
    unsigned fingerprint = model->seed;
    for (std::size_t i = 0; i < size; ++i) fingerprint = (fingerprint * 16777619u) ^ bytes[i];
    std::size_t count = 0;
    for (unsigned i = 0; i < 4 && count < capacity; ++i) {
        const double score = mock_score(fingerprint, i); // Transitive shared-library dependency.
        if (score < threshold) continue;
        output[count++] = {static_cast<int>(i % 3), score,
                           0.05 + i * 0.15, 0.10 + i * 0.10, 0.15, 0.20};
    }
    return static_cast<int>(count);
}

extern "C" const char* mock_engine_version() { return "mock-engine/1.0 (no real inference)"; }
