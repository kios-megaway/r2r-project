/**
 * @file test_primitive_registry.cpp
 * @brief PrimitiveRegistry unit testing
 *
 * Test coverage:
 * 1. Registered in primitive
 * 2. Source Query
 * 3. Capability List
 * 4. Border Situation
 */

#include "catch.hpp"
#include <algorithm>
#include "r2r/core/primitive_registry.hpp"
#include "r2r/core/primitives.hpp"

using namespace r2r::core;

// Simple primitive for testing
class TestPrimitive : public IPrimitive {
public:
    explicit TestPrimitive(const std::string& name) : name_(name) {}

    std::string name() const override { return name_; }

    double estimate_cost() const override { return 1.0; }

protected:
    ExecutionResult execute_internal(const PrimitiveContext& ctx) override {
        ExecutionResult result;
        result.success = true;
        result.message = "Test execution successful";
        return result;
    }

private:
    std::string name_;
};

TEST_CASE("PrimitiveRegistry - 基本操作", "[primitive_registry]") {
    PrimitiveRegistry registry;

    SECTION("初始化") {
        auto capabilities = registry.list_capabilities();
        REQUIRE(capabilities.empty());
    }
}

TEST_CASE("PrimitiveRegistry - 原语注册", "[primitive_registry]") {
    PrimitiveRegistry registry;

    SECTION("注册单个原语") {
        auto prim = std::make_shared<TestPrimitive>("TestAction");
        REQUIRE_NOTHROW(registry.register_primitive(prim));

        auto capabilities = registry.list_capabilities();
        REQUIRE_FALSE(capabilities.empty());
    }

    SECTION("注册多个原语") {
        auto prim1 = std::make_shared<TestPrimitive>("Action1");
        auto prim2 = std::make_shared<TestPrimitive>("Action2");
        auto prim3 = std::make_shared<TestPrimitive>("Action3");

        registry.register_primitive(prim1);
        registry.register_primitive(prim2);
        registry.register_primitive(prim3);

        auto capabilities = registry.list_capabilities();
        REQUIRE(capabilities.size() == 3);
    }
}

TEST_CASE("PrimitiveRegistry - 原语查询", "[primitive_registry]") {
    PrimitiveRegistry registry;

    SECTION("查询已注册的原语") {
        auto prim = std::make_shared<TestPrimitive>("QueryTest");
        registry.register_primitive(prim);

        auto found = registry.get_primitive("QueryTest");
        REQUIRE(found != nullptr);
        REQUIRE(found->name() == "QueryTest");
    }

    SECTION("查询不存在的原语") {
        auto found = registry.get_primitive("NonExistent");
        REQUIRE(found == nullptr);
    }

    SECTION("静默查询") {
        auto prim = std::make_shared<TestPrimitive>("SilentTest");
        registry.register_primitive(prim);

        auto found = registry.get_primitive_silent("SilentTest");
        REQUIRE(found != nullptr);

        auto not_found = registry.get_primitive_silent("NonExistent");
        REQUIRE(not_found == nullptr);
    }
}

TEST_CASE("PrimitiveRegistry - 能力列表", "[primitive_registry]") {
    PrimitiveRegistry registry;

    SECTION("空列表") {
        auto capabilities = registry.list_capabilities();
        REQUIRE(capabilities.empty());
    }

    SECTION("多原语列表") {
        for (int i = 0; i < 5; i++) {
            auto prim = std::make_shared<TestPrimitive>("Action" + std::to_string(i));
            registry.register_primitive(prim);
        }

        auto capabilities = registry.list_capabilities();
        REQUIRE(capabilities.size() == 5);
    }
}

TEST_CASE("PrimitiveRegistry - 泛型查询", "[primitive_registry]") {
    PrimitiveRegistry registry;

    SECTION("泛型查询存在的原语") {
        auto prim = std::make_shared<TestPrimitive>("GenericTest");
        registry.register_primitive(prim);

        auto found = registry.get<TestPrimitive>("GenericTest");
        REQUIRE(found != nullptr);
    }

    SECTION("泛型查询不存在的原语") {
        auto found = registry.get<TestPrimitive>("NonExistent");
        REQUIRE(found == nullptr);
    }
}

TEST_CASE("PrimitiveRegistry - 边界情况", "[primitive_registry]") {
    PrimitiveRegistry registry;

    SECTION("重复注册") {
        auto prim1 = std::make_shared<TestPrimitive>("Duplicate");
        auto prim2 = std::make_shared<TestPrimitive>("Duplicate");

        registry.register_primitive(prim1);
        registry.register_primitive(prim2);

        // After-registration should cover the front.
        auto capabilities = registry.list_capabilities();
        REQUIRE(capabilities.size() == 1);
    }

    SECTION("长原语名") {
        std::string long_name(1000, 'x');
        auto prim = std::make_shared<TestPrimitive>(long_name);

        REQUIRE_NOTHROW(registry.register_primitive(prim));

        auto found = registry.get_primitive(long_name);
        REQUIRE(found != nullptr);
    }

    SECTION("空字符串查询") {
        auto found = registry.get_primitive("");
        REQUIRE(found == nullptr);
    }
}

TEST_CASE("PrimitiveRegistry - 原语执行", "[primitive_registry]") {
    PrimitiveRegistry registry;

    SECTION("注册并执行原语") {
        auto prim = std::make_shared<TestPrimitive>("ExecuteTest");
        registry.register_primitive(prim);

        auto found = registry.get_primitive("ExecuteTest");
        REQUIRE(found != nullptr);

        // Implementation through generic_execute
        auto future = found->generic_execute("{}");
        auto result = future.get();
        REQUIRE(result.success);
    }
}

#include "r2r/core/primitive_catalog.hpp"

TEST_CASE("PrimitiveCatalog::module_to_id 保留作者后缀", "[catalog][author]") {
    using C = PrimitiveCatalog;
    REQUIRE(C::module_to_id("R2R_Vision_Detect") == "R2R.Vision.Detect");
    REQUIRE(C::module_to_id("R2R_Vision_Detect__acme") == "R2R.Vision.Detect__acme");
    // '.' '_', back and forth.
    std::string m = "R2R.Vision.Detect__acme";
    std::replace(m.begin(), m.end(), '.', '_');
    REQUIRE(C::module_to_id(m) == "R2R.Vision.Detect__acme");
    // The end suffix is not an author.
    REQUIRE(C::module_to_id("R2R_A_B__") == "R2R.A.B..");
}
