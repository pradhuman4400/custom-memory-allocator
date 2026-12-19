$ErrorActionPreference = "Stop"

New-Item -ItemType Directory -Force -Path build | Out-Null

$cflags = @("-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-pthread", "-Iinclude", "-Isrc")
$core   = @("src/os_platform.c", "src/allocator.c")

Write-Host "=== Compiling unit tests, multi-thread tests, and benchmark ==="
& gcc @cflags @core "tests/test_unit.c" -o "build/test_unit.exe"
& gcc @cflags @core "tests/test_multithread.c" -o "build/test_multithread.exe"
& gcc @cflags @core "bench/bench_alloc.c" -o "build/bench_alloc.exe"

Write-Host "`n=== Running Unit Tests ==="
& ".\build\test_unit.exe"

Write-Host "`n=== Running Multi-Thread Tests ==="
& ".\build\test_multithread.exe"

Write-Host "`n=== Running Benchmark ==="
& ".\build\bench_alloc.exe"
