#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "vec/vector/column_vector.hpp"
#include "vec/vector/data_chunk.hpp"
#include "vec/vector/memory.hpp"
#include "vec/vector/selection_vector.hpp"
#include "vec/vector/types.hpp"
#include "vec/vector/validity_mask.hpp"

namespace {

using namespace vec::vector;

TEST(VectorMemoryTest, AlignedBufferAndThreadArenaAlignment) {
    ThreadArena arena;
    for (size_t sz : {size_t{8}, size_t{64}, size_t{1024}, size_t{8192}}) {
        AlignedBuffer buf(sz, arena.Monotonic(), kCacheLineAlignment);
        ASSERT_NE(buf.Data(), nullptr);
        EXPECT_EQ(reinterpret_cast<uintptr_t>(buf.Data()) % kCacheLineAlignment, 0u);
    }

    void* pool_ptr = AllocateAligned(arena.Pool(), 512, kCacheLineAlignment);
    ASSERT_NE(pool_ptr, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(pool_ptr) % kCacheLineAlignment, 0u);
    DeallocateAligned(arena.Pool(), pool_ptr, 512, kCacheLineAlignment);

    arena.Reset();
    void* reused = AllocateAligned(arena.Monotonic(), 128, kCacheLineAlignment);
    ASSERT_NE(reused, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(reused) % kCacheLineAlignment, 0u);
}

TEST(StringViewTest, InlineAndHeapStorageAndComparisons) {
    ThreadArena arena;

    auto s_empty = StringView::FromString("", arena.Monotonic());
    EXPECT_TRUE(s_empty.IsInline());
    EXPECT_EQ(s_empty.ToStringView(), "");

    auto s_short = StringView::FromString("MAIL", arena.Monotonic());
    EXPECT_TRUE(s_short.IsInline());
    EXPECT_EQ(s_short.ToStringView(), "MAIL");

    auto s_exact12 = StringView::FromString("123456789012", arena.Monotonic());
    EXPECT_TRUE(s_exact12.IsInline());
    EXPECT_EQ(s_exact12.ToStringView(), "123456789012");

    auto s_long1 = StringView::FromString("1234567890123", arena.Monotonic());
    auto s_long2 = StringView::FromString("1234567890124", arena.Monotonic());
    EXPECT_FALSE(s_long1.IsInline());
    EXPECT_FALSE(s_long2.IsInline());
    EXPECT_EQ(s_long1.ToStringView(), "1234567890123");
    EXPECT_EQ(s_long2.ToStringView(), "1234567890124");

    EXPECT_EQ(s_exact12, StringView::MakeInline("123456789012"));
    EXPECT_NE(s_exact12, s_long1);
    EXPECT_LT(s_exact12, s_long1);
    EXPECT_LT(s_long1, s_long2);
    EXPECT_LT(s_empty, s_short);
}

TEST(ValidityMaskTest, InlineAndLargeCapacityBitOps) {
    ValidityMask mask(kVectorSize);
    EXPECT_TRUE(mask.IsAllValid());
    EXPECT_EQ(mask.CountValid(100), 100u);

    mask.SetInvalid(0);
    mask.SetInvalid(63);
    mask.SetInvalid(64);
    mask.SetInvalid(99);
    EXPECT_FALSE(mask.IsAllValid());
    EXPECT_FALSE(mask.IsValid(0));
    EXPECT_TRUE(mask.IsValid(1));
    EXPECT_FALSE(mask.IsValid(63));
    EXPECT_FALSE(mask.IsValid(64));
    EXPECT_EQ(mask.CountValid(100), 96u);

    ValidityMask other(kVectorSize);
    other.SetInvalid(1);
    other.SetInvalid(64);
    mask.AndWith(other, 100);
    EXPECT_FALSE(mask.IsValid(1));
    EXPECT_EQ(mask.CountValid(100), 95u);

    // Large capacity (RowGroup size = 65536)
    ValidityMask large(65536);
    EXPECT_TRUE(large.IsAllValid());
    large.SetInvalid(65535);
    EXPECT_FALSE(large.IsValid(65535));
    EXPECT_EQ(large.CountValid(65536), 65535u);
}

TEST(ColumnVectorTest, AllTypesAlignmentAndEncodings) {
    ThreadArena arena;

    for (DataType t : {DataType::kInt64, DataType::kFloat64, DataType::kBool, DataType::kString}) {
        ColumnVector vec(t, kVectorSize, arena.Monotonic());
        EXPECT_EQ(vec.Encoding(), VectorEncoding::kFlat);
        EXPECT_EQ(reinterpret_cast<uintptr_t>(vec.RawData()) % kCacheLineAlignment, 0u);
    }

    // Constant encoding + Flatten
    auto c_int = ColumnVector::MakeConstant(DataType::kInt64, int64_t{42}, kVectorSize,
                                            arena.Monotonic());
    EXPECT_EQ(c_int.Encoding(), VectorEncoding::kConstant);
    EXPECT_EQ(std::get<int64_t>(c_int.GetValue(0)), 42);
    EXPECT_EQ(std::get<int64_t>(c_int.GetValue(500)), 42);
    c_int.Flatten(16);
    EXPECT_EQ(c_int.Encoding(), VectorEncoding::kFlat);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(c_int.RawData()) % kCacheLineAlignment, 0u);
    for (size_t i = 0; i < 16; ++i) {
        EXPECT_EQ(c_int.Data<int64_t>()[i], 42);
    }

    // Constant NULL
    auto c_null = ColumnVector::MakeConstant(DataType::kFloat64, std::monostate{});
    EXPECT_FALSE(c_null.IsValid(10));
    EXPECT_TRUE(std::holds_alternative<std::monostate>(c_null.GetValue(10)));
    c_null.Flatten(8);
    for (size_t i = 0; i < 8; ++i) {
        EXPECT_FALSE(c_null.IsValid(i));
    }

    // Dictionary encoding via Slice + nested Slice composition
    auto base = std::make_shared<ColumnVector>(DataType::kInt64);
    for (size_t i = 0; i < 10; ++i) {
        if (i == 4) {
            base->SetValue(i, std::monostate{});
        } else {
            base->SetValue(i, static_cast<int64_t>(i * 10));
        }
    }

    SelectionVector sel1;
    sel1.SetIndex(0, 2);
    sel1.SetIndex(1, 4);  // NULL in base
    sel1.SetIndex(2, 7);
    sel1.SetIndex(3, 9);
    sel1.SetCount(4);

    auto sliced1 = std::make_shared<ColumnVector>(DataType::kInt64);
    sliced1->Slice(base, sel1, 4);
    EXPECT_EQ(sliced1->Encoding(), VectorEncoding::kDictionary);
    EXPECT_EQ(std::get<int64_t>(sliced1->GetValue(0)), 20);
    EXPECT_FALSE(sliced1->IsValid(1));
    EXPECT_EQ(std::get<int64_t>(sliced1->GetValue(2)), 70);
    EXPECT_EQ(std::get<int64_t>(sliced1->GetValue(3)), 90);

    SelectionVector sel2;
    sel2.SetIndex(0, 3);  // -> 90
    sel2.SetIndex(1, 1);  // -> NULL
    sel2.SetCount(2);

    ColumnVector sliced2(DataType::kInt64);
    sliced2.Slice(sliced1, sel2, 2);
    EXPECT_EQ(sliced2.Dictionary(), base);  // Composed without nesting
    EXPECT_EQ(std::get<int64_t>(sliced2.GetValue(0)), 90);
    EXPECT_FALSE(sliced2.IsValid(1));

    sliced2.Flatten(2);
    EXPECT_EQ(sliced2.Encoding(), VectorEncoding::kFlat);
    EXPECT_EQ(sliced2.Data<int64_t>()[0], 90);
    EXPECT_FALSE(sliced2.IsValid(1));
}

TEST(DataChunkTest, SelectionCompositionCompactIfSparseAndCopyTo) {
    ThreadArena arena;
    DataChunk chunk;
    chunk.Initialize({DataType::kInt64, DataType::kFloat64, DataType::kBool, DataType::kString},
                     kVectorSize, arena.Monotonic());

    constexpr size_t kRows = 100;
    for (size_t i = 0; i < kRows; ++i) {
        if (i % 7 == 0) {
            chunk.Column(0).SetValue(i, std::monostate{});
        } else {
            chunk.Column(0).SetValue(i, static_cast<int64_t>(i));
        }
        chunk.Column(1).SetValue(i, static_cast<double>(i) * 0.5);
        chunk.Column(2).SetValue(i, (i % 2) == 0);
        chunk.Column(3).SetValue(
            i, StringView::FromString("row_" + std::to_string(i), arena.Monotonic()));
    }
    chunk.SetCardinality(kRows);

    // Filter 1: keep even rows (50 rows -> 50% density, above 25% threshold)
    SelectionVector sel1;
    size_t cnt1 = 0;
    for (size_t i = 0; i < kRows; i += 2) {
        sel1.SetIndex(cnt1++, static_cast<uint16_t>(i));
    }
    sel1.SetCount(cnt1);
    chunk.ApplySelection(sel1, cnt1);
    EXPECT_TRUE(chunk.HasSelection());
    EXPECT_EQ(chunk.Size(), 50u);
    EXPECT_FALSE(chunk.CompactIfSparse(0.25));
    EXPECT_TRUE(chunk.HasSelection());

    // Filter 2: keep every 5th of the 50 -> 10 rows (10% density < 25%)
    SelectionVector sel2;
    size_t cnt2 = 0;
    for (size_t i = 0; i < 50; i += 5) {
        sel2.SetIndex(cnt2++, static_cast<uint16_t>(i));
    }
    sel2.SetCount(cnt2);
    chunk.ApplySelection(sel2, cnt2);
    EXPECT_EQ(chunk.Size(), 10u);

    // CopyTo before compaction should match logical rows 0, 10, 20, ..., 90
    DataChunk copied;
    copied.Initialize({DataType::kInt64, DataType::kFloat64, DataType::kBool, DataType::kString});
    chunk.CopyTo(copied);
    EXPECT_EQ(copied.Size(), 10u);
    EXPECT_FALSE(copied.HasSelection());
    for (size_t i = 0; i < 10; ++i) {
        const size_t orig = i * 10;
        if (orig % 7 == 0) {
            EXPECT_FALSE(copied.Column(0).IsValid(i));
        } else {
            EXPECT_EQ(std::get<int64_t>(copied.Column(0).GetValue(i)), static_cast<int64_t>(orig));
        }
        EXPECT_DOUBLE_EQ(std::get<double>(copied.Column(1).GetValue(i)),
                         static_cast<double>(orig) * 0.5);
        EXPECT_EQ(std::get<bool>(copied.Column(2).GetValue(i)), true);
        EXPECT_EQ(std::get<StringView>(copied.Column(3).GetValue(i)).ToString(),
                  "row_" + std::to_string(orig));
    }

    // Now CompactIfSparse should trigger
    EXPECT_TRUE(chunk.CompactIfSparse(0.25));
    EXPECT_FALSE(chunk.HasSelection());
    EXPECT_EQ(chunk.Size(), 10u);
    EXPECT_EQ(chunk.RawSize(), 10u);
    for (size_t i = 0; i < 10; ++i) {
        const size_t orig = i * 10;
        if (orig % 7 == 0) {
            EXPECT_FALSE(chunk.Column(0).IsValid(i));
        } else {
            EXPECT_EQ(std::get<int64_t>(chunk.Column(0).GetValue(i)), static_cast<int64_t>(orig));
        }
    }
}

TEST(DataChunkTest, RandomizedPropertyFilterAndCompact) {
    std::mt19937_64 rng(1234567);
    ThreadArena arena;

    for (int trial = 0; trial < 25; ++trial) {
        const size_t n = 1 + (rng() % kVectorSize);
        DataChunk chunk;
        chunk.Initialize({DataType::kInt64, DataType::kString}, kVectorSize, arena.Monotonic());

        std::vector<bool> expected_valid(n);
        std::vector<int64_t> expected_ints(n);
        std::vector<std::string> expected_strs(n);

        for (size_t i = 0; i < n; ++i) {
            expected_valid[i] = (rng() % 5) != 0;
            expected_ints[i] = static_cast<int64_t>(rng() % 100000);
            const size_t slen = rng() % 24;
            expected_strs[i] = std::string(slen, static_cast<char>('a' + (rng() % 26)));

            if (expected_valid[i]) {
                chunk.Column(0).SetValue(i, expected_ints[i]);
                chunk.Column(1).SetValue(
                    i, StringView::FromString(expected_strs[i], arena.Monotonic()));
            } else {
                chunk.Column(0).SetValue(i, std::monostate{});
                chunk.Column(1).SetValue(i, std::monostate{});
            }
        }
        chunk.SetCardinality(n);

        SelectionVector sel;
        size_t sel_cnt = 0;
        std::vector<size_t> kept;
        for (size_t i = 0; i < n; ++i) {
            if ((rng() % 3) == 0) {
                sel.SetIndex(sel_cnt++, static_cast<uint16_t>(i));
                kept.push_back(i);
            }
        }
        sel.SetCount(sel_cnt);
        chunk.ApplySelection(sel, sel_cnt);
        chunk.Compact();

        ASSERT_EQ(chunk.Size(), kept.size());
        for (size_t i = 0; i < kept.size(); ++i) {
            const size_t orig = kept[i];
            EXPECT_EQ(chunk.Column(0).IsValid(i), expected_valid[orig]);
            EXPECT_EQ(chunk.Column(1).IsValid(i), expected_valid[orig]);
            if (expected_valid[orig]) {
                EXPECT_EQ(std::get<int64_t>(chunk.Column(0).GetValue(i)), expected_ints[orig]);
                EXPECT_EQ(std::get<StringView>(chunk.Column(1).GetValue(i)).ToString(),
                          expected_strs[orig]);
            }
        }
        arena.Reset();
    }
}

}  // namespace
