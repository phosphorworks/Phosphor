// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdlib>
#include <new>

#if defined(__SANITIZE_ADDRESS__)
#define PHOSPHOR_HAS_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define PHOSPHOR_HAS_ASAN 1
#endif
#endif

#if !defined(PHOSPHOR_HAS_ASAN) && !(defined(PHOSPHOR_TRACY_ENABLED) && defined(TRACY_ENABLE))
#define PHOSPHOR_COUNT_GLOBAL_NEW 1

namespace PhosphorTest {
inline thread_local bool g_countAllocations = false;
inline thread_local std::size_t g_allocCount = 0;
} // namespace PhosphorTest

#if defined(__GNUC__) || defined(__clang__)
#define PHOSPHOR_TEST_NOINLINE [[gnu::noinline]]
#else
#define PHOSPHOR_TEST_NOINLINE
#endif

PHOSPHOR_TEST_NOINLINE void* operator new(std::size_t size)
{
    if (PhosphorTest::g_countAllocations) {
        ++PhosphorTest::g_allocCount;
    }
    void* p = std::malloc(size == 0 ? 1 : size);
    if (!p) {
        throw std::bad_alloc();
    }
    return p;
}

PHOSPHOR_TEST_NOINLINE void* operator new[](std::size_t size)
{
    if (PhosphorTest::g_countAllocations) {
        ++PhosphorTest::g_allocCount;
    }
    void* p = std::malloc(size == 0 ? 1 : size);
    if (!p) {
        throw std::bad_alloc();
    }
    return p;
}

PHOSPHOR_TEST_NOINLINE void operator delete(void* p) noexcept
{
    std::free(p);
}

PHOSPHOR_TEST_NOINLINE void operator delete(void* p, std::size_t) noexcept
{
    std::free(p);
}

PHOSPHOR_TEST_NOINLINE void operator delete[](void* p) noexcept
{
    std::free(p);
}

PHOSPHOR_TEST_NOINLINE void operator delete[](void* p, std::size_t) noexcept
{
    std::free(p);
}

PHOSPHOR_TEST_NOINLINE void* operator new(std::size_t size, std::align_val_t al)
{
    if (PhosphorTest::g_countAllocations) {
        ++PhosphorTest::g_allocCount;
    }
    const std::size_t alignment = static_cast<std::size_t>(al);
    const std::size_t rounded = ((size + alignment - 1) / alignment) * alignment;
    void* p = std::aligned_alloc(alignment, rounded == 0 ? alignment : rounded);
    if (!p) {
        throw std::bad_alloc();
    }
    return p;
}

PHOSPHOR_TEST_NOINLINE void* operator new[](std::size_t size, std::align_val_t al)
{
    if (PhosphorTest::g_countAllocations) {
        ++PhosphorTest::g_allocCount;
    }
    const std::size_t alignment = static_cast<std::size_t>(al);
    const std::size_t rounded = ((size + alignment - 1) / alignment) * alignment;
    void* p = std::aligned_alloc(alignment, rounded == 0 ? alignment : rounded);
    if (!p) {
        throw std::bad_alloc();
    }
    return p;
}

PHOSPHOR_TEST_NOINLINE void operator delete(void* p, std::align_val_t) noexcept
{
    std::free(p);
}

PHOSPHOR_TEST_NOINLINE void operator delete(void* p, std::size_t, std::align_val_t) noexcept
{
    std::free(p);
}

PHOSPHOR_TEST_NOINLINE void operator delete[](void* p, std::align_val_t) noexcept
{
    std::free(p);
}

PHOSPHOR_TEST_NOINLINE void operator delete[](void* p, std::size_t, std::align_val_t) noexcept
{
    std::free(p);
}

#undef PHOSPHOR_TEST_NOINLINE
#endif
