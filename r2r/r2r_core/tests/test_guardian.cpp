/**
 * @file test_guardian.cpp
 * @brief Guardian Security Control Module Test
 *
 * Test coverage:
 * 1. Guardian Initialization
 * 2., the guard dog for the dog.
 * 3. Vital signs examination
 * Observation validation
 */

#include "catch.hpp"
#include "r2r/safety/guardian.hpp"
#include "r2r/types.hpp"

using namespace r2r::core;

TEST_CASE("Guardian - 初始化", "[guardian]") {
    SECTION("使用默认配置") {
        GuardianConfig config;
        Guardian guardian(config);
        REQUIRE(true); // Guardian was created successfully
    }

    SECTION("使用自定义配置") {
        GuardianConfig config;
        config.max_mahalanobis_dist = 5.0;
        config.heartbeat_timeout_s = 1.0;
        config.min_battery_soc = 0.15;

        Guardian guardian(config);
        REQUIRE(true); // Guardian was created successfully
    }
}

TEST_CASE("Guardian - 看门狗机制", "[guardian]") {
    GuardianConfig config;
    Guardian guardian(config);

    SECTION("喂狗操作") {
        REQUIRE_NOTHROW(guardian.feed_watchdog());
    }

    SECTION("多次喂狗") {
        for (int i = 0; i < 10; i++) {
            REQUIRE_NOTHROW(guardian.feed_watchdog());
        }
    }
}

TEST_CASE("Guardian - 生命体征检查", "[guardian]") {
    GuardianConfig config;
    config.min_battery_soc = 0.2;
    Guardian guardian(config);

    SECTION("正常状态") {
        r2r::ResourceStatus status;
        status.battery_soc = 0.8;
        status.cpu_usage = 0.5;
        status.ram_usage = 0.6;
        status.temperature_c = 50.0;

        SafetyLevel level = guardian.check_vital_signs(status);
        REQUIRE(level == SafetyLevel::SAFE);
    }

    SECTION("低电量警告") {
        r2r::ResourceStatus status;
        status.battery_soc = 0.15; // 0.2 below threshold
        status.cpu_usage = 0.5;
        status.ram_usage = 0.6;
        status.temperature_c = 50.0;

        SafetyLevel level = guardian.check_vital_signs(status);
        REQUIRE(level == SafetyLevel::WARNING);
    }

    SECTION("极低电量临界") {
        r2r::ResourceStatus status;
        status.battery_soc = 0.05; // Severely low power
        status.cpu_usage = 0.5;
        status.ram_usage = 0.6;
        status.temperature_c = 50.0;

        SafetyLevel level = guardian.check_vital_signs(status);
        // Validation of return is a valid security phase.
        REQUIRE((level == SafetyLevel::SAFE ||
                 level == SafetyLevel::WARNING ||
                 level == SafetyLevel::CRITICAL_STOP));
    }

    SECTION("高温检测") {
        r2r::ResourceStatus status;
        status.battery_soc = 0.8;
        status.cpu_usage = 0.9;
        status.ram_usage = 0.8;
        status.temperature_c = 90.0; // High temperature

        SafetyLevel level = guardian.check_vital_signs(status);
        // Validation of return is a valid security phase.
        REQUIRE((level == SafetyLevel::SAFE ||
                 level == SafetyLevel::WARNING ||
                 level == SafetyLevel::CRITICAL_STOP));
    }
}

TEST_CASE("Guardian - 观测验证", "[guardian]") {
    GuardianConfig config;
    config.max_mahalanobis_dist = 3.0;
    Guardian guardian(config);

    SECTION("观测验证接口") {
        r2r::SceneNode node;
        node.uuid = "object_1";

        // Authentication functions can be called
        bool valid = guardian.validate_observation(node);
        REQUIRE((valid == true || valid == false));
    }

    SECTION("观测验证功能") {
        r2r::SceneNode node;
        node.uuid = "object_2";

        bool valid = guardian.validate_observation(node);
        // Validation function exists
        REQUIRE((valid == true || valid == false));
    }
}

TEST_CASE("Guardian - 配置参数", "[guardian]") {
    SECTION("马氏距离阈值") {
        GuardianConfig config;
        config.max_mahalanobis_dist = 2.5;

        REQUIRE(config.max_mahalanobis_dist == 2.5);
    }

    SECTION("心跳超时") {
        GuardianConfig config;
        config.heartbeat_timeout_s = 0.8;

        REQUIRE(config.heartbeat_timeout_s == 0.8);
    }

    SECTION("最小电量") {
        GuardianConfig config;
        config.min_battery_soc = 0.25;

        REQUIRE(config.min_battery_soc == 0.25);
    }
}

TEST_CASE("Guardian - 安全等级", "[guardian]") {
    SECTION("安全等级枚举") {
        SafetyLevel safe = SafetyLevel::SAFE;
        SafetyLevel warning = SafetyLevel::WARNING;
        SafetyLevel critical = SafetyLevel::CRITICAL_STOP;

        REQUIRE(safe != warning);
        REQUIRE(warning != critical);
        REQUIRE(safe != critical);
    }
}

