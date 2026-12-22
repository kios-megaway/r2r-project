# Stand-in for two third-party libraries. They are built outside package/lib;
# the SDK must bundle them explicitly, including their versioned SONAMEs.
add_library(mock_score SHARED src/mock_score.cpp)
add_library(mock_engine SHARED src/mock_engine.cpp)
foreach(target mock_score mock_engine)
    target_include_directories(${target} PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
    set_target_properties(${target} PROPERTIES VERSION 1.2.0 SOVERSION 1)
endforeach()
target_link_libraries(mock_engine PRIVATE mock_score)
