#include <r2r/primitive.hpp>

r2r::Json echo(r2r::Context& ctx) {
    return {{"echo", ctx.param<std::string>("message", "hello")}};
}

R2R_PRIMITIVE(echo)
