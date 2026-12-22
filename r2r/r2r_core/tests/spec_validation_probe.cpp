// Test driver: feed the production C++ validator the same corpus as Python.
#include <r2r/core/primitive_spec.hpp>
#include <iostream>
#include <r2r/core/request_contract.hpp>
int main() {
    using nlohmann::json;
    json input;
    std::cin >> input;
    if(input.is_object() && input.contains("values")) {
        auto output=json::array();
        for(const auto& item:input["values"])try {
            r2r::core::validate_request_schema(item.at("schema"));
            output.push_back({{"value",r2r::core::normalize_request_value(item.at("value"),item.at("schema"))},{"valid",true}});
        } catch(const std::exception& error){output.push_back({{"valid",false},{"error",error.what()}});}
        std::cout<<output.dump();return 0;
    }
    auto output = json::array();
    for (const auto& spec : input) {
        auto errors = r2r::core::validate_primitive_spec(spec);
        json result = {{"errors", errors}};
        if (errors.empty()) result["roundtrip"] = r2r::core::PrimitiveSpec::from_json(spec).to_json();
        output.push_back(result);
    }
    std::cout << output.dump();
}
