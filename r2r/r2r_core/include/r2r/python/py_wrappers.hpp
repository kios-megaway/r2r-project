#pragma once

#include <pybind11/pybind11.h>
#include <memory>
#include <vector>
#include <string>
#include "r2r/core/primitives.hpp"

namespace py = pybind11;

namespace r2r::python {

using namespace r2r::core;

// IoutputStream
class PyOutputStream {
public:
    PyOutputStream(std::shared_ptr<IOutputStream> stream) : stream_(stream) {}

    bool write(py::bytes data) {
        if (!stream_) return false;
        // Convert bytes - vector <uint8_t>
        std::string s = data;
        std::vector<uint8_t> vec(s.begin(), s.end());
        return stream_->write(vec);
    }

    void close() { if (stream_) stream_->close(); }
private:
    std::shared_ptr<IOutputStream> stream_;
};

// Packaging IInputStread
class PyInputStream {
public:
    PyInputStream(std::shared_ptr<IInputStream> stream) : stream_(stream) {}

    py::bytes read(int timeout_ms) {
        if (!stream_) return py::bytes("");
        auto vec = stream_->read(timeout_ms);
        if (vec.empty()) return py::bytes("");
        return py::bytes(reinterpret_cast<char*>(vec.data()), vec.size());
    }

    void close() { if (stream_) stream_->close(); }
private:
    std::shared_ptr<IInputStream> stream_;
};

// Packaging PrimitiveContext
class PyPrimitiveContext {
public:
    // Hold C++ quote ( to ensure that Python refers to valid ) during call
    PyPrimitiveContext(const PrimitiveContext& ctx) : ctx_(ctx) {}

    std::shared_ptr<PyOutputStream> open_output(const std::string& port) {
        auto stream = ctx_.open_output(port);
        if (stream) return std::make_shared<PyOutputStream>(stream);
        return nullptr;
    }

    std::shared_ptr<PyInputStream> open_input(const std::string& port) {
        auto stream = ctx_.open_input(port);
        if (stream) return std::make_shared<PyInputStream>(stream);
        return nullptr;
    }

    // [Fix] Exposure cancellation interface
    bool is_cancelled() const {
        return ctx_.is_cancelled();
    }

private:
    const PrimitiveContext& ctx_;
};

} // namespace r2r::python
