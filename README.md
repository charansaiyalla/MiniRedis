# MiniRedis

A production-style educational implementation of an in-memory key-value database inspired by Redis.

## Overview

MiniRedis is built from scratch in Modern C++20 to understand how high-performance storage engines are designed and implemented.

This project focuses on software engineering principles, clean architecture, modular design, testing, and performance rather than simply recreating Redis commands.

## Project Goals

- Learn storage engine internals
- Understand software architecture
- Practice modern C++20
- Build a production-style codebase
- Follow professional Git workflow
- Implement persistence, TTL, and LRU incrementally

## Planned Features

- SET
- GET
- DELETE
- EXISTS
- SIZE
- CLEAR
- HELP
- TTL (Future)
- LRU Eviction (Future)
- Persistence (Future)
- Logging (Future)

## Technologies

- C++20
- CMake (3.20+) with Ninja
- GCC (MinGW-w64 via MSYS2 on Windows)
- Git
- GoogleTest (Later)

## Repository Structure

```
MiniRedis/
│
├── docs/
├── include/
│   ├── cli/
│   ├── parser/
│   ├── processor/
│   └── storage/
├── src/
│   ├── cli/
│   ├── parser/
│   ├── processor/
│   ├── storage/
│   └── main.cpp
├── tests/
│   ├── cli/
│   ├── parser/
│   ├── processor/
│   └── storage/
├── README.md
├── CMakeLists.txt
└── .gitignore
```

Empty module directories contain a `.gitkeep` placeholder so Git tracks them.

## Building

```
cmake -S . -B build -G Ninja
cmake --build build
./build/MiniRedis
```

## Status

🚧 Under Development. The project skeleton and build system are in place; the
executable currently only prints `MiniRedis Starting...`. No database
functionality is implemented yet.