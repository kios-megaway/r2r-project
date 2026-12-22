# CppEcho

这个例子展示默认的函数式 C++ 原语：业务源码只有一个函数和一行导出宏。ID、参数和版本统一放在 `r2r_package.yaml`；CMake 使用独立 SDK。

在 R2R 源码根目录：

```bash
./build/bin/r2r_cli build ./primitives/cpp/example
./build/bin/r2r_cli pack ./primitives/cpp/example --out /tmp/echo.tar.gz
./build/bin/r2r_cli install /tmp/echo.tar.gz --config /path/to/node.yaml
```

也可以直接使用 CMake：

```bash
cmake -S primitives/cpp/example -B /tmp/cpp-echo -DCMAKE_PREFIX_PATH="$PWD/build/sdk"
cmake --build /tmp/cpp-echo
```

产物是 `build/package/`（直接 CMake 时在指定的构建目录下）。该二进制包安装到工程的 `cpp_primitive_dir/R2R_Example_CppEcho/`，节点 manifest 声明能力后通过 `R2R.Example.CppEcho` 调用。默认源码示例目录不参与自动发现。

返回值为业务 JSON，例如 `{"echo":"hello"}`；异常由运行时转换为失败结果。需要模型缓存时再使用 `r2r::Primitive` 的 `init/execute/cleanup` 类接口。

完整说明见工程文档 `docs/developer-guide/primitives/cpp-primitives.md`。
