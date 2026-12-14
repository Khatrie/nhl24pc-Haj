# Host tests for the bind-time changes (claude/pipeline-reuse-sig)

These build on Linux or macOS with a plain compiler. They are not part of the CMake build.
Run them from this folder. `EXT` is the repo's `externals` folder with submodules checked out.

## Spec signature (P2-G)

Checks that two sets of guest words with the same `StageSpecialization::WalkSignature` output
always give an identical specialization (`Assign` + the cache's `SpecIdentical`). It uses random
buffers, images (including the depth, cube and mip-fallback cases), samplers, FMASKs and vertex
attributes, with random bit flips. Dropping any bit from a signature mask makes it fail.

```
EXT=../../externals
g++ -std=c++23 -O1 -fsanitize=address,undefined -DFMT_HEADER_ONLY -I../../src \
  -I$EXT/fmt/include -I$EXT/vulkan-headers/include -I$EXT/vma/include -I$EXT/robin-map/include \
  -I$EXT/xbyak -I$EXT/magic_enum/include -I$EXT/toml11 -I$EXT/sirit/include -I$EXT/xxhash \
  -I$EXT/ext-boost -I$EXT/half/include -I$EXT/json/include \
  test_spec_signature.cpp spec_signature/log_stubs.cpp -o test_spec_signature
./test_spec_signature   # expect "failures 0"
```

## Copy worker (lazy wake)

Stress test of `GuestCopyWorker` with stub `core`/`common` headers from `copy_worker_stub/`.
Run it under ThreadSanitizer, and once with `NHLPORT_COPY_LAZY_WAKE=0`.

```
g++ -std=c++20 -O1 -g -fsanitize=thread -Icopy_worker_stub -I../../src test_copy_worker.cpp \
  ../../src/video_core/buffer_cache/guest_copy_worker.cpp -o test_copy_worker -lpthread
./test_copy_worker
```

`bench_copy_worker.cpp` builds the same way and prints the cost of `EndBatch` and `Drain` per
draw (4 small copies per draw, 20 us between draws). On the cloud machine: about 7,000 ns per
draw with `NHLPORT_COPY_LAZY_WAKE=0`, about 1,100 ns with the default.
