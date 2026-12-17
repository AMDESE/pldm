#include "rde/multipart_send_plan.hpp"

#include <gtest/gtest.h>

using namespace pldm::rde;

namespace
{
constexpr size_t headerBytes =
    sizeof(pldm_msg_hdr) + PLDM_RDE_MULTIPART_SEND_REQ_FIXED_BYTES;
} // namespace

TEST(MultipartSendPlan, CapacityTakesHeaderFixedFieldsAndChecksumOffTheLimit)
{
    EXPECT_EQ(multipartSendCapacity(1024),
              1024 - headerBytes - multipartSendChecksumBytes);
}

TEST(MultipartSendPlan, CapacityIsZeroWhenTheLimitLeavesNoRoomForData)
{
    EXPECT_EQ(multipartSendCapacity(0), 0u);
    EXPECT_EQ(multipartSendCapacity(headerBytes + multipartSendChecksumBytes),
              0u);
    EXPECT_EQ(
        multipartSendCapacity(headerBytes + multipartSendChecksumBytes + 1),
        1u);
}

TEST(MultipartSendPlan, PayloadThatFitsIsOneStartAndEndChunk)
{
    auto chunk = planMultipartSendChunk(100, 0, 1000);
    ASSERT_TRUE(chunk.has_value());
    EXPECT_EQ(chunk->transferFlag, PLDM_RDE_START_AND_END);
    EXPECT_EQ(chunk->offset, 0u);
    EXPECT_EQ(chunk->length, 100u);
    EXPECT_TRUE(chunk->isLast);
}

TEST(MultipartSendPlan, PayloadThatFillsTheCapacityExactlyIsOneChunk)
{
    auto chunk = planMultipartSendChunk(1000, 0, 1000);
    ASSERT_TRUE(chunk.has_value());
    EXPECT_EQ(chunk->transferFlag, PLDM_RDE_START_AND_END);
    EXPECT_EQ(chunk->length, 1000u);
}

TEST(MultipartSendPlan, OneByteOverTheCapacityNeedsTwoChunks)
{
    auto first = planMultipartSendChunk(1001, 0, 1000);
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first->transferFlag, PLDM_RDE_START);
    EXPECT_EQ(first->length, 1000u);
    EXPECT_FALSE(first->isLast);

    auto last =
        planMultipartSendChunk(1001, first->offset + first->length, 1000);
    ASSERT_TRUE(last.has_value());
    EXPECT_EQ(last->transferFlag, PLDM_RDE_END);
    EXPECT_EQ(last->offset, 1000u);
    EXPECT_EQ(last->length, 1u);
    EXPECT_TRUE(last->isLast);
}

TEST(MultipartSendPlan, ChunksBetweenFirstAndLastAreMiddle)
{
    auto middle = planMultipartSendChunk(2500, 1000, 1000);
    ASSERT_TRUE(middle.has_value());
    EXPECT_EQ(middle->transferFlag, PLDM_RDE_MIDDLE);
    EXPECT_EQ(middle->offset, 1000u);
    EXPECT_EQ(middle->length, 1000u);
    EXPECT_FALSE(middle->isLast);
}

TEST(MultipartSendPlan, NothingToSendWhenThePayloadIsDoneOrThereIsNoRoom)
{
    EXPECT_FALSE(planMultipartSendChunk(0, 0, 1000).has_value());
    EXPECT_FALSE(planMultipartSendChunk(100, 100, 1000).has_value());
    EXPECT_FALSE(planMultipartSendChunk(100, 101, 1000).has_value());
    EXPECT_FALSE(planMultipartSendChunk(100, 0, 0).has_value());
}

TEST(MultipartSendPlan, EveryPayloadSizeIsCoveredOnceInOrder)
{
    constexpr size_t capacity = 1002;
    for (size_t size = 1; size <= 5 * capacity + 3; ++size)
    {
        size_t offset = 0;
        size_t chunks = 0;
        while (offset < size)
        {
            auto chunk = planMultipartSendChunk(size, offset, capacity);
            ASSERT_TRUE(chunk.has_value()) << "size " << size;
            EXPECT_EQ(chunk->offset, offset);
            EXPECT_GE(chunk->length, 1u);
            EXPECT_LE(chunk->length, capacity);
            EXPECT_EQ(chunk->isLast, offset + chunk->length == size);

            const bool first = (offset == 0);
            const uint8_t want =
                first
                    ? (chunk->isLast ? PLDM_RDE_START_AND_END : PLDM_RDE_START)
                    : (chunk->isLast ? PLDM_RDE_END : PLDM_RDE_MIDDLE);
            EXPECT_EQ(chunk->transferFlag, want) << "size " << size;

            offset += chunk->length;
            ++chunks;
        }
        EXPECT_EQ(offset, size);
        EXPECT_EQ(chunks, (size + capacity - 1) / capacity);
    }
}
