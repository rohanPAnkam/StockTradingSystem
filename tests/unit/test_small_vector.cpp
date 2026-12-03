#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "exchange/small_vector.h"

namespace exchange {
namespace {

TEST(SmallVectorTest, InlineStorageNeedsNoAllocation) {
    SmallVector<int, 4> values;
    values.push_back(1);
    values.push_back(2);
    values.push_back(3);
    EXPECT_EQ(values.size(), 3u);
    EXPECT_EQ(values.capacity(), 4u);
    EXPECT_EQ(values[0], 1);
    EXPECT_EQ(values[2], 3);
    EXPECT_EQ(values.front(), 1);
    EXPECT_EQ(values.back(), 3);

    // Range iteration.
    int sum = 0;
    for (int value : values) {
        sum += value;
    }
    EXPECT_EQ(sum, 6);
}

TEST(SmallVectorTest, SpillsToHeapBeyondInlineCapacity) {
    SmallVector<int, 2> values;
    for (std::size_t i = 0; i < 10; ++i) {
        values.push_back(static_cast<int>(i));
    }
    EXPECT_EQ(values.size(), 10u);
    EXPECT_GE(values.capacity(), 10u);
    for (std::size_t i = 0; i < 10; ++i) {
        EXPECT_EQ(values[i], static_cast<int>(i));
    }
}

TEST(SmallVectorTest, ClearDestroysElements) {
    SmallVector<std::string, 2> values;
    values.emplace_back("hello");
    values.emplace_back("world");
    values.emplace_back("spill"); // heap
    EXPECT_EQ(values.size(), 3u);
    values.clear();
    EXPECT_TRUE(values.empty());
    EXPECT_EQ(values.size(), 0u);
    // Reuse after clear.
    values.push_back("again");
    EXPECT_EQ(values.size(), 1u);
    EXPECT_EQ(values[0], "again");
}

TEST(SmallVectorTest, MoveConstructionAndAssignment) {
    SmallVector<int, 2> a;
    a.push_back(1);
    a.push_back(2);
    a.push_back(3); // heap

    SmallVector<int, 2> b(std::move(a));
    EXPECT_EQ(b.size(), 3u);
    EXPECT_EQ(b[2], 3);

    SmallVector<int, 2> c;
    c.push_back(9);
    c = std::move(b);
    EXPECT_EQ(c.size(), 3u);
    EXPECT_EQ(c[0], 1);
    EXPECT_EQ(c[2], 3);

    // Inline-to-inline move.
    SmallVector<int, 2> d;
    d.push_back(7);
    d.push_back(8);
    SmallVector<int, 2> e(std::move(d));
    EXPECT_EQ(e.size(), 2u);
    EXPECT_EQ(e[0], 7);
    EXPECT_EQ(e[1], 8);
}

TEST(SmallVectorTest, HeapToHeapMoveAssignment) {
    // Regression test for the move-assignment leak (M1 in
    // docs/audit-report.md): clear() kept the destination heap, then
    // steal_from overwrote the pointer. Run under ASan to catch the leak.
    SmallVector<int, 2> dst;
    for (std::size_t i = 0; i < 10; ++i) {
        dst.push_back(static_cast<int>(i)); // spills to heap
    }
    SmallVector<int, 2> src;
    for (std::size_t i = 0; i < 10; ++i) {
        src.push_back(static_cast<int>(100 + i)); // heap too
    }

    dst = std::move(src);

    EXPECT_EQ(dst.size(), 10u);
    for (std::size_t i = 0; i < 10; ++i) {
        EXPECT_EQ(dst[i], static_cast<int>(100 + i));
    }
    // The source was emptied without losing its elements.
    EXPECT_TRUE(src.empty());
}

TEST(SmallVectorTest, CopyWorksForInlineAndHeap) {
    SmallVector<int, 2> a;
    a.push_back(1);
    a.push_back(2);
    a.push_back(3);

    SmallVector<int, 2> b = a;
    EXPECT_EQ(b.size(), 3u);
    EXPECT_EQ(b[2], 3);
    b[2] = 99;
    EXPECT_EQ(a[2], 3); // deep copy

    SmallVector<int, 2> c;
    c.push_back(5);
    c = b;
    EXPECT_EQ(c.size(), 3u);
    EXPECT_EQ(c[2], 99);
}

TEST(SmallVectorTest, Equality) {
    SmallVector<int, 2> a;
    SmallVector<int, 2> b;
    a.push_back(1);
    b.push_back(1);
    EXPECT_EQ(a, b);
    a.push_back(2);
    EXPECT_NE(a, b);
}

TEST(SmallVectorTest, ReserveBeforePush) {
    SmallVector<int, 2> values;
    values.reserve(100);
    EXPECT_GE(values.capacity(), 100u);
    EXPECT_EQ(values.size(), 0u);
    for (int i = 0; i < 50; ++i) {
        values.push_back(i);
    }
    EXPECT_EQ(values.size(), 50u);
    EXPECT_EQ(values[49], 49);
}

} // namespace
} // namespace exchange
