/**
 * @file test_task_registry.cpp
 * @brief TaskRegistry unit testing
 *
 * Test coverage:
 * 1. Task Registration and Query
 * 2. JSON Load
 * 3. Task List
 * 4. Border Situation
 */

#include "catch.hpp"
#include "r2r/collab/task_registry.hpp"
#include <fstream>
#include <filesystem>
#include <chrono>
#include "r2r/core/config_loader.hpp"

using namespace r2r::collab;

TEST_CASE("TaskRegistry - 基本操作", "[registry]") {
    TaskRegistry registry;

    SECTION("初始化") {
        auto tasks = registry.list_tasks();
        REQUIRE(tasks.empty());
    }
}

TEST_CASE("TaskRegistry - JSON 加载", "[registry]") {
    TaskRegistry registry;

    SECTION("加载简单任务") {
        std::string json_content = R"({
            "tasks": [
                {
                    "id": "simple_task",
                    "type": "graph",
                    "steps": [
                        {
                            "step_id": "step1",
                            "action": "Navigation.MoveTo"
                        }
                    ]
                }
            ]
        })";

        bool loaded = registry.load_from_json_string(json_content);
        REQUIRE(loaded);

        auto tasks = registry.list_tasks();
        REQUIRE_FALSE(tasks.empty());
    }

    SECTION("加载多个任务") {
        std::string json_content = R"({
            "tasks": [
                {
                    "id": "task1",
                    "type": "graph",
                    "steps": []
                },
                {
                    "id": "task2",
                    "type": "graph",
                    "steps": []
                }
            ]
        })";

        bool loaded = registry.load_from_json_string(json_content);
        REQUIRE(loaded);

        auto tasks = registry.list_tasks();
        REQUIRE(tasks.size() >= 2);
    }

    SECTION("加载无效 JSON") {
        std::string invalid_json = "not a valid json";

        bool loaded = registry.load_from_json_string(invalid_json);
        REQUIRE_FALSE(loaded);
    }
}

TEST_CASE("TaskRegistry - 任务查询", "[registry]") {
    TaskRegistry registry;

    SECTION("查询存在的任务") {
        std::string json_content = R"({
            "tasks": [
                {
                    "id": "query_test",
                    "type": "graph",
                    "steps": [
                        {
                            "step_id": "step1",
                            "action": "Action1"
                        }
                    ]
                }
            ]
        })";

        registry.load_from_json_string(json_content);

        auto plan = registry.get_plan("query_test");
        REQUIRE(plan.has_value());
    }

    SECTION("查询不存在的任务") {
        auto plan = registry.get_plan("non_existent");
        REQUIRE_FALSE(plan.has_value());
    }
}

TEST_CASE("TaskRegistry - 文件加载", "[registry]") {
    TaskRegistry registry;
    std::string test_file = "/tmp/test_task_registry.json";

    SECTION("从文件加载") {
        // Create Test File
        std::ofstream ofs(test_file);
        ofs << R"({
            "tasks": [
                {
                    "id": "file_task",
                    "type": "graph",
                    "steps": []
                }
            ]
        })";
        ofs.close();

        bool loaded = registry.load_config(test_file);
        REQUIRE(loaded);

        // Cleaning
        std::filesystem::remove(test_file);
    }

    SECTION("加载不存在的文件") {
        bool loaded = registry.load_config("/tmp/non_existent_file.json");
        REQUIRE_FALSE(loaded);
    }
}

TEST_CASE("TaskRegistry - 任务列表", "[registry]") {
    TaskRegistry registry;

    SECTION("空注册表") {
        auto tasks = registry.list_tasks();
        REQUIRE(tasks.empty());
    }

    SECTION("多任务列表") {
        std::string json_content = R"({
            "tasks": [
                {"id": "task_a", "type": "graph", "steps": []},
                {"id": "task_b", "type": "graph", "steps": []},
                {"id": "task_c", "type": "graph", "steps": []}
            ]
        })";

        registry.load_from_json_string(json_content);

        auto tasks = registry.list_tasks();
        REQUIRE(tasks.size() == 3);
    }
}

TEST_CASE("TaskRegistry - 复杂任务计划", "[registry]") {
    TaskRegistry registry;

    SECTION("带依赖的任务") {
        std::string json_content = R"({
            "tasks": [
                {
                    "id": "complex_task",
                    "type": "graph",
                    "steps": [
                        {
                            "step_id": "step1",
                            "action": "Action1",
                            "depends_on": []
                        },
                        {
                            "step_id": "step2",
                            "action": "Action2",
                            "depends_on": ["step1"]
                        }
                    ]
                }
            ]
        })";

        bool loaded = registry.load_from_json_string(json_content);
        REQUIRE(loaded);

        auto plan = registry.get_plan("complex_task");
        REQUIRE(plan.has_value());
    }

    SECTION("带角色的任务") {
        std::string json_content = R"({
            "tasks": [
                {
                    "id": "role_task",
                    "type": "graph",
                    "roles": ["robot1", "robot2"],
                    "steps": []
                }
            ]
        })";

        bool loaded = registry.load_from_json_string(json_content);
        REQUIRE(loaded);

        auto plan = registry.get_plan("role_task");
        REQUIRE(plan.has_value());
    }
}

TEST_CASE("TaskRegistry - 边界情况", "[registry]") {
    TaskRegistry registry;

    SECTION("空 JSON 对象") {
        std::string json_content = R"({"tasks": []})";

        bool loaded = registry.load_from_json_string(json_content);
        // Empty _Other Organiser
        REQUIRE(loaded);
    }

    SECTION("空任务列表") {
        std::string json_content = R"({"tasks": []})";

        bool loaded = registry.load_from_json_string(json_content);
        REQUIRE(loaded);

        auto tasks = registry.list_tasks();
        REQUIRE(tasks.empty());
    }

    SECTION("长任务ID") {
        std::string long_id(1000, 'x');
        std::string json_content = R"({
            "tasks": [
                {
                    "id": ")" + long_id + R"(",
                    "type": "graph",
                    "steps": []
                }
            ]
        })";

        bool loaded = registry.load_from_json_string(json_content);
        REQUIRE(loaded);
    }
}

namespace {
struct TaskFiles {
    std::filesystem::path root=std::filesystem::temp_directory_path()/("r2r-task-registry-"+
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    TaskFiles(){std::filesystem::create_directories(root/"nested");}
    ~TaskFiles(){std::filesystem::remove_all(root);}
    void write(const std::string& path,const std::string& content){std::ofstream(root/path)<<content;}
};
}
TEST_CASE("TaskRegistry multi-source reload is atomic and retains running plan copies", "[registry]") {
    TaskFiles files;
    files.write("one.yaml","tasks:\n  - id: reception\n    name: 接待\n    steps: []\n");
    files.write("nested/two.json",R"({"tasks":[{"id":"patrol","steps":[]}]})");
    TaskRegistry registry;
    auto initial=registry.load_sources({files.root.string()},true);
    REQUIRE(initial["tasks"].size()==2);
    auto captured=registry.get_plan("reception");
    files.write("one.yaml","tasks:\n  - id: reception\n    name: 接待新版\n    steps: []\n");
    auto reload=registry.reload(initial["revision"]);
    REQUIRE(registry.get_plan("reception")->at("name")=="接待新版");
    REQUIRE(captured->at("name")=="接待");
    files.write("broken.yaml","tasks: [");
    REQUIRE_THROWS(registry.reload(reload["revision"]));
    REQUIRE(registry.snapshot()==reload);
    std::filesystem::remove(files.root/"broken.yaml");
    files.write("duplicate.yaml","id: reception\nsteps: []\n");
    REQUIRE_THROWS_AS(registry.reload(reload["revision"]),TaskRegistryError);
    REQUIRE(registry.snapshot()==reload);
    std::filesystem::remove(files.root/"duplicate.yaml");
    std::filesystem::remove(files.root/"nested/two.json");
    auto deleted=registry.reload(reload["revision"]);
    REQUIRE_FALSE(registry.get_plan("patrol").has_value());
    REQUIRE(deleted["tasks"].size()==1);
}
TEST_CASE("TaskRegistry revisions prevent lost updates and malformed loads never partially commit", "[registry]") {
    TaskRegistry registry;
    REQUIRE(registry.load_from_json_string(R"({"tasks":[{"id":"keep","steps":[]}]})"));
    const auto before=registry.snapshot();
    REQUIRE_FALSE(registry.load_from_json_string(R"({"tasks":[{"id":"new"},{"id":3}]})"));
    REQUIRE(registry.snapshot()==before);
    REQUIRE_FALSE(registry.load_from_json_string(R"({"tasks":[{"id":"dup"},{"id":"dup"}]})"));
    auto added=registry.put({{"id","added"},{"steps",nlohmann::json::array()}},before["revision"]);
    REQUIRE_THROWS_AS(registry.remove("keep",before["revision"]),TaskRegistryError);
    auto removed=registry.remove("added",added["revision"]);
    REQUIRE_FALSE(registry.get_plan("added"));
    REQUIRE(registry.describe("keep")["revision"]==removed["revision"]);
    REQUIRE_THROWS_AS(registry.describe("missing"),TaskRegistryError);
    REQUIRE_THROWS_AS(registry.reload(removed["revision"]),TaskRegistryError);
}
TEST_CASE("TaskRegistry source merge preserves other definitions and missing-source reload fails safely", "[registry]") {
    TaskFiles files;
    files.write("one.yaml","id: first\nsteps: []\n");
    files.write("two.yaml","id: second\nsteps: []\n");
    TaskRegistry registry;
    auto first=registry.load_sources({(files.root/"one.yaml").string()},true);
    auto merged=registry.load_sources({(files.root/"two.yaml").string()},false,first["revision"]);
    REQUIRE(merged["tasks"].size()==2);
    std::filesystem::remove(files.root/"one.yaml");
    REQUIRE_THROWS_AS(registry.reload(merged["revision"]),TaskRegistryError);
    REQUIRE(registry.snapshot()==merged);
    auto empty=registry.load_sources({(files.root/"missing.yaml").string()},true,merged["revision"],true);
    REQUIRE(empty["tasks"].empty());
}

TEST_CASE("RuntimeConfig resolves multiple task sources and retains legacy task files", "[registry][config]") {
    TaskFiles files;
    files.write("config.yaml","tasks:\n  config_paths: [one.yaml, nested]\n");
    auto cfg=r2r::core::RuntimeConfig::load((files.root/"config.yaml").string());
    REQUIRE(cfg.tasks.config_paths.size()==2);
    REQUIRE(cfg.tasks.config_paths[0]==(files.root/"one.yaml").string());
    REQUIRE(cfg.tasks.config_paths[1]==(files.root/"nested").string());
    files.write("config.yaml","tasks:\n  config_path: one.yaml\n");
    cfg=r2r::core::RuntimeConfig::load((files.root/"config.yaml").string());
    REQUIRE(cfg.tasks.config_paths==std::vector<std::string>{cfg.tasks.config_path});
    files.write("config.yaml","tasks:\n  config_path: one.yaml\n  config_paths: [two.yaml]\n");
    REQUIRE_THROWS(r2r::core::RuntimeConfig::load((files.root/"config.yaml").string()));
}

TEST_CASE("TaskRegistry rejects file identity conflicts without poisoning future reload", "[registry]") {
    TaskFiles files;
    files.write("one.yaml","id: same\nsteps: []\n");
    files.write("two.yaml","id: same\nsteps: []\n");
    TaskRegistry registry;
    auto before=registry.load_sources({(files.root/"one.yaml").string()},true);
    REQUIRE_THROWS_AS(registry.load_sources({(files.root/"two.yaml").string()},false,before["revision"]),TaskRegistryError);
    REQUIRE(registry.snapshot()==before);
    REQUIRE(registry.reload(before["revision"])["tasks"].size()==1);
}

TEST_CASE("TaskRegistry preserves quoted YAML scalar types", "[registry][authoring]") {
    TaskFiles files;
    files.write("strings.yaml", "tasks:\n- id: strings\n  graph_version: 2\n  input:\n"
        "    camera: \"001\"\n    flag: 'true'\n    version: !!str 2\n    count: 2\n    ratio: 1e2\n  steps: []\n");
    TaskRegistry registry;
    registry.load_sources({(files.root / "strings.yaml").string()}, true);
    const auto input = registry.get_plan("strings")->at("input");
    REQUIRE(input["camera"] == "001");
    REQUIRE(input["flag"] == "true");
    REQUIRE(input["version"] == "2");
    REQUIRE(input["count"].is_number_integer());
    REQUIRE(input["ratio"] == 100.0);
}

TEST_CASE("TaskRegistry rejects duplicate YAML keys without replacing the live registry", "[registry][authoring]") {
    TaskFiles files;
    files.write("task.yaml", "id: original\nsteps: []\n");
    TaskRegistry registry;
    const auto initial = registry.load_sources({(files.root / "task.yaml").string()}, true);
    SECTION("duplicate parameters") {
        files.write("task.yaml", "id: changed\nsteps:\n- step_id: first\n  action: Test\n  params:\n    text: first\n    text: second\n");
    }
    SECTION("duplicate steps") {
        files.write("task.yaml", "id: changed\nsteps: []\nsteps: []\n");
    }
    try {
        registry.reload(initial["revision"]);
        FAIL("Duplicate keys must reject the entire reload");
    } catch (const TaskRegistryError& error) {
        REQUIRE(error.code == "DUPLICATE_YAML_KEY");
        REQUIRE(std::string(error.what()).find("line ") != std::string::npos);
    }
    REQUIRE(registry.get_plan("original").has_value());
    REQUIRE_FALSE(registry.get_plan("changed").has_value());
}
