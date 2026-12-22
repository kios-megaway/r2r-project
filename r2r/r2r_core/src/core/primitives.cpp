#include "r2r/core/primitives.hpp"

namespace r2r::core {

// Examples of static plants
static PrimitiveContext::TunnelFactory g_tunnel_out_factory = nullptr;
static PrimitiveContext::InputFactory g_tunnel_in_factory = nullptr;

// [ fixes ] to achieve a two-parameter setup function
void PrimitiveContext::set_tunnel_factory(TunnelFactory out_fac, InputFactory in_fac) {
    g_tunnel_out_factory = out_fac;
    g_tunnel_in_factory = in_fac;
}

std::shared_ptr<IOutputStream> PrimitiveContext::open_output(const std::string& port_name) const {
    auto it = io_tunnels.find("out:" + port_name);
    if (it == io_tunnels.end()) it = io_tunnels.find(port_name);
    if (it == io_tunnels.end()) {
        spdlog::error("[PrimitiveContext] Output port '{}' not found in tunnels.", port_name);
        return nullptr;
    }
    if (!g_tunnel_out_factory) {
        spdlog::error("[PrimitiveContext] Tunnel OUT factory not initialized.");
        return nullptr;
    }
    return g_tunnel_out_factory(it->second);
}

std::shared_ptr<IInputStream> PrimitiveContext::open_input(const std::string& port_name) const {
    auto it = io_tunnels.find("in:" + port_name);
    if (it == io_tunnels.end()) it = io_tunnels.find(port_name);
    if (it == io_tunnels.end()) {
        spdlog::error("[PrimitiveContext] Input port '{}' not found in tunnels.", port_name);
        return nullptr;
    }
    if (!g_tunnel_in_factory) {
        spdlog::error("[PrimitiveContext] Tunnel IN factory not initialized.");
        return nullptr;
    }
    return g_tunnel_in_factory(it->second);
}

} // namespace r2r::core
