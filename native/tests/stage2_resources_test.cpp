// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Standalone test for src/core/native_rc2_resources.cpp (Stage 2 resource table
// and upload-page set). No emulator, no googletest:
//   g++ -std=c++23 -O1 -pthread -Isrc native/tests/stage2_resources_test.cpp
//       src/core/native_rc2_resources.cpp -o stage2_test && ./stage2_test
// (one line; from the repository root)

#include <atomic>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include "core/native_rc2_resources.h"

using namespace Core::NativeRc2;

namespace {

int failures = 0;

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);              \
      ++failures;                                                              \
    }                                                                          \
  } while (0)

/// A fake RC2 object laid out like the PRX's (STAGE2_RESOURCES.md 2).
struct FakeObject {
  alignas(16) u8 bytes[0x200]{};

  template <typename T> void Set(u32 offset, T value) {
    std::memcpy(bytes + offset, &value, sizeof(T));
  }
  const u8 *Ptr() const { return bytes; }
  u64 Addr() const { return reinterpret_cast<u64>(bytes); }
};

FakeObject MakeBuffer(u64 gpu, u32 size, u16 bind = 0x14f, u8 heap = 1) {
  FakeObject o;
  o.Set<u32>(ResourceLayout::OffDimension, 1);
  o.Set<u32>(ResourceLayout::OffSize, size);
  o.Set<u16>(ResourceLayout::OffBindFlags, bind);
  o.Set<u8>(ResourceLayout::OffHeapKind, heap);
  o.Set<u64>(ResourceLayout::OffBufferGpu, gpu);
  return o;
}

FakeObject MakeTexture(u64 gpu, u8 format, u8 mips) {
  FakeObject o;
  o.Set<u32>(ResourceLayout::OffDimension, 3);
  o.Set<u8>(ResourceLayout::OffFormat, format);
  o.Set<u8>(ResourceLayout::OffMips, mips);
  o.Set<u64>(ResourceLayout::OffTextureGpu, gpu);
  return o;
}

void TestReadResource() {
  const FakeObject page = MakeBuffer(0x1000'0000, 0x10000);
  const ResourceInfo p = ReadResource(page.Ptr(), "Rc2::UploadBufferPage");
  CHECK(p.kind == ResourceKind::Buffer);
  CHECK(p.upload_page);
  CHECK(p.gpu_address == 0x1000'0000);
  CHECK(p.size == 0x10000);
  CHECK(p.bind_flags == 0x14f);
  CHECK(p.heap_kind == 1);
  CHECK(p.name == "Rc2::UploadBufferPage");

  // A name that only starts like the page name is not a page.
  const ResourceInfo q = ReadResource(page.Ptr(), "Rc2::UploadBufferPageX");
  CHECK(!q.upload_page);
  CHECK(q.name.empty()); // small buffer, no name kept

  const FakeObject big = MakeBuffer(0x2000'0000, 12 << 20);
  const ResourceInfo b = ReadResource(big.Ptr(), "SomeFrameResource");
  CHECK(!b.upload_page);
  CHECK(b.name == "SomeFrameResource");
  const ResourceInfo unnamed = ReadResource(big.Ptr(), nullptr);
  CHECK(unnamed.name.empty());

  const FakeObject tex = MakeTexture(0x3000'0000, 0x22, 9);
  const ResourceInfo t = ReadResource(tex.Ptr(), "tex");
  CHECK(t.kind == ResourceKind::Texture);
  CHECK(t.gpu_address == 0x3000'0000);
  CHECK(t.format == 0x22);
  CHECK(t.mips == 9);
  CHECK(t.size == 0);
  CHECK(!t.upload_page);
}

void TestUploadPageSet() {
  UploadPageSet set;
  CHECK(set.Count() == 0);
  CHECK(!set.Contains(0x1000, 4));
  set.Add(1, 0x1000, 0x2000);
  set.Add(2, 0x4000, 0x5000);
  CHECK(set.Count() == 2);
  CHECK(set.Contains(0x1000, 0x1000));
  CHECK(set.Contains(0x1ff0, 0x10));
  CHECK(!set.Contains(0x1ff0, 0x11)); // runs past the page
  CHECK(!set.Contains(0x0ff0, 0x20)); // starts before it
  CHECK(!set.Contains(0x2000, 4));    // gap
  CHECK(set.Contains(0x4800, 0x100));
  CHECK(!set.Contains(0x4800, 0));
  CHECK(!set.Contains(~u64{0} - 2, 8)); // wraps
  // Ranges never span two pages, even adjacent ones.
  set.Add(3, 0x2000, 0x3000);
  CHECK(!set.Contains(0x1f00, 0x200));
  // Re-adding an object moves it.
  set.Add(1, 0x8000, 0x9000);
  CHECK(!set.Contains(0x1000, 4));
  CHECK(set.Contains(0x8000, 4));
  CHECK(set.Count() == 3);
  // A new object at an old begin replaces the old one.
  set.Add(4, 0x8000, 0x8800);
  CHECK(set.Count() == 3);
  CHECK(!set.Contains(0x8900, 4));
  CHECK(!set.Remove(1));
  CHECK(set.Remove(4));
  CHECK(set.Remove(2));
  CHECK(set.Remove(3));
  CHECK(set.Count() == 0);
  CHECK(!set.Remove(3));
}

void TestResourceTable() {
  ResourceTable table;
  const u64 g0 = table.Generation();
  const FakeObject big = MakeBuffer(0x2000'0000, 12 << 20);
  table.OnCreate(ReadResource(big.Ptr(), "FrameResourceHeap"));
  CHECK(table.Generation() == g0 + 1);
  CHECK(table.Size() == 1);
  auto hit = table.FindNamedBuffer(0x2000'0000 + (5 << 20));
  CHECK(hit && hit->name == "FrameResourceHeap");
  CHECK(!table.FindNamedBuffer(0x2000'0000 + (12 << 20)));
  CHECK(!table.FindNamedBuffer(0x1fff'ffff));
  auto found = table.Find(big.Addr());
  CHECK(found && found->size == (12u << 20));

  // A second, separate object.
  FakeObject reused = big;
  reused.Set<u64>(ResourceLayout::OffBufferGpu, 0x5000'0000);
  table.OnCreate(ReadResource(reused.Ptr(), "Other"));
  CHECK(table.Size() == 2);
  CHECK(table.OnDestroy(big.Addr()));
  CHECK(!table.FindNamedBuffer(0x2000'0000));
  CHECK(table.FindNamedBuffer(0x5000'0010));
  CHECK(table.OnDestroy(reused.Addr()));
  CHECK(!table.OnDestroy(reused.Addr()));
  CHECK(table.Size() == 0);

  // Same object pointer created twice.
  FakeObject same = MakeBuffer(0x6000'0000, 2 << 20);
  table.OnCreate(ReadResource(same.Ptr(), "A"));
  same.Set<u64>(ResourceLayout::OffBufferGpu, 0x7000'0000);
  table.OnCreate(ReadResource(same.Ptr(), "B"));
  CHECK(table.Size() == 1);
  CHECK(!table.FindNamedBuffer(0x6000'0000));
  auto b = table.FindNamedBuffer(0x7000'0000);
  CHECK(b && b->name == "B");
}

void TestNativeResourcesFlow() {
  NativeResources res;
  FakeObject page = MakeBuffer(0x1000'0000, 0x10000);
  res.HandleCreate(page.Ptr(), "Rc2::UploadBufferPage");
  CHECK(res.pages.Contains(0x1000'0100, 0x40));
  CHECK(res.table.Size() == 1);

  // A page whose GPU address is not set yet waits in pending until it is.
  FakeObject late = MakeBuffer(0, 0x10000);
  res.HandleCreate(late.Ptr(), "Rc2::UploadBufferPage");
  CHECK(res.pending.Count() == 1);
  res.PromotePending();
  CHECK(res.pending.Count() == 1);
  late.Set<u64>(ResourceLayout::OffBufferGpu, 0x2000'0000);
  res.PromotePending();
  CHECK(res.pending.Count() == 0);
  CHECK(res.pages.Contains(0x2000'fff0, 0x10));

  // Destroying a pending page drops it without reading it again.
  FakeObject gone = MakeBuffer(0, 0x10000);
  res.HandleCreate(gone.Ptr(), "Rc2::UploadBufferPage");
  res.HandleDestroy(gone.Addr());
  CHECK(res.pending.Count() == 0);

  res.HandleDestroy(page.Addr());
  CHECK(!res.pages.Contains(0x1000'0100, 0x40));
  res.HandleDestroy(late.Addr());
  CHECK(res.pages.Count() == 0);
  CHECK(res.table.Size() == 0);
  CHECK(res.creates.load() == 3);
  CHECK(res.destroys.load() == 3);

  // Ordinary resources never become pages.
  FakeObject vb = MakeBuffer(0x3000'0000, 0x1000, 0x8000, 0);
  res.HandleCreate(vb.Ptr(), "VertexBuffer");
  CHECK(!res.pages.Contains(0x3000'0000, 4));
  res.HandleCreate(nullptr, nullptr);
  res.HandleDestroy(0);
  CHECK(res.creates.load() == 4);
}

void TestConcurrency() {
  NativeResources res;
  constexpr int Pages = 64;
  std::vector<FakeObject> objects;
  objects.reserve(Pages);
  for (int i = 0; i < Pages; ++i) {
    objects.push_back(MakeBuffer(0x1'0000'0000ull + u64(i) * 0x20000, 0x10000));
  }
  std::atomic<bool> stop{false};
  std::atomic<u64> bad{0};
  // Page 0 is never destroyed, so every Contains() on it must succeed.
  res.HandleCreate(objects[0].Ptr(), "Rc2::UploadBufferPage");
  std::thread reader([&] {
    while (!stop.load()) {
      if (!res.pages.Contains(0x1'0000'0000ull + 0x80, 0x40)) {
        bad.fetch_add(1);
      }
      (void)res.pages.Contains(0x1'0000'0000ull + 0x20000 * 7, 0x40);
    }
  });
  std::vector<std::thread> writers;
  for (int w = 0; w < 3; ++w) {
    writers.emplace_back([&, w] {
      for (int round = 0; round < 2000; ++round) {
        for (int i = 1 + w; i < Pages; i += 3) {
          res.HandleCreate(objects[i].Ptr(), "Rc2::UploadBufferPage");
        }
        for (int i = 1 + w; i < Pages; i += 3) {
          res.HandleDestroy(objects[i].Addr());
        }
      }
    });
  }
  for (auto &t : writers) {
    t.join();
  }
  stop.store(true);
  reader.join();
  CHECK(bad.load() == 0);
  CHECK(res.pages.Count() == 1);
  CHECK(res.table.Size() == 1);
}

} // Anonymous namespace

int main() {
  TestReadResource();
  TestUploadPageSet();
  TestResourceTable();
  TestNativeResourcesFlow();
  TestConcurrency();
  if (failures == 0) {
    std::printf("stage2_resources_test: all passed\n");
    return 0;
  }
  std::printf("stage2_resources_test: %d failed\n", failures);
  return 1;
}
