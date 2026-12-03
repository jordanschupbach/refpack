set positional-arguments

default:
    @just --list

configure:
    cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug

build: configure
    cmake --build build

run *args: build
    ./build/refpack-gui "$@"

cli *args: build
    ./build/refpack "$@"

test: build
    ctest --test-dir build --output-on-failure
