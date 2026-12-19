$ErrorActionPreference = "Stop"

New-Item -ItemType Directory -Force -Path build | Out-Null

$cflags = @("-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-pthread", "-Iinclude", "-Isrc")
$core   = @("src/os_platform.c", "src/allocator.c")

Write-Host "=== Compiling unit tests, multi-thread tests, and benchmark ==="
& gcc @cflags @core "tests/test_unit.c" -o "build/test_unit.exe"; if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& gcc @cflags @core "tests/test_multithread.c" -o "build/test_multithread.exe"; if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& gcc @cflags @core "bench/bench_alloc.c" -o "build/bench_alloc.exe"; if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& gcc @cflags @core "bench/bench_quant.c" -o "build/bench_quant.exe"; if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "`n=== Running Unit Tests ==="
& ".\build\test_unit.exe"; if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "`n=== Running Multi-Thread Tests ==="
& ".\build\test_multithread.exe"; if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "`n=== Running Benchmark ==="
& ".\build\bench_alloc.exe"; if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "`n=== Running Quant Stress & Tail-Latency Suite ==="
& ".\build\bench_quant.exe"; if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
