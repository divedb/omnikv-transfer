# omnikv-transfer

A C++20 starter project built with CMake and Ninja.

## Requirements

- C++20 compiler
- CMake 3.21 or newer
- Ninja

## Build and run

```sh
cmake --preset debug
cmake --build --preset debug
./build/debug/omnikv-transfer
```

Use `release` in place of `debug` for an optimized build. The CMake presets also generate
`compile_commands.json` in each build directory for editor tooling.

The application entry point is [`src/main.cpp`](src/main.cpp). Add source files to the target in
`CMakeLists.txt` as the project grows.
