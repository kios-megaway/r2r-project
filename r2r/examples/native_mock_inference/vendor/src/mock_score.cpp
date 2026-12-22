#include "mock_engine.hpp"

extern "C" double mock_score(unsigned fingerprint, unsigned object_index) {
    const unsigned value = fingerprint ^ (0x9e3779b9u * (object_index + 1));
    return 0.35 + static_cast<double>(value % 650) / 1000.0;
}
