#pragma once

extern "C"
{
#include <libpldm/base.h>
#include <libpldm/rde.h>
}

#include <cstddef>
#include <cstdint>
#include <optional>

namespace pldm::rde
{

/** @brief Bytes of data integrity checksum that the last chunk carries. */
inline constexpr size_t multipartSendChecksumBytes = sizeof(uint32_t);

/**
 * @struct MultipartSendChunk
 * @brief One RDEMultipartSend request of a payload sent in several parts.
 */
struct MultipartSendChunk
{
    uint8_t transferFlag; // PLDM_RDE_START, _MIDDLE, _END or _START_AND_END
    size_t offset;        // First payload byte of the chunk.
    size_t length;        // Payload bytes of the chunk, without the checksum.
    bool isLast;          // The chunk that ends the payload and has checksum.
};

/**
 * @brief Payload bytes one RDEMultipartSend request can carry.
 *
 * mcMaxTransferChunkSizeBytes limits the whole PLDM message, so the PLDM
 * header and the fixed fields of the request come off it. The room for the
 * checksum of the last chunk comes off every chunk, so a chunk never changes
 * size when it turns out to be the last one.
 *
 * @param[in] mcMaxTransferChunkSize - mcMaxTransferChunkSizeBytes in bytes
 * @return payload bytes per chunk, 0 when the limit leaves no room for data
 */
constexpr size_t multipartSendCapacity(size_t mcMaxTransferChunkSize)
{
    constexpr size_t overhead =
        sizeof(pldm_msg_hdr) + PLDM_RDE_MULTIPART_SEND_REQ_FIXED_BYTES +
        multipartSendChecksumBytes;
    return mcMaxTransferChunkSize > overhead ? mcMaxTransferChunkSize - overhead
                                             : 0;
}

/**
 * @brief Plan the chunk of a payload that starts at @p offset.
 *
 * @param[in] payloadSize - size of the whole payload in bytes
 * @param[in] offset - payload bytes already sent
 * @param[in] capacity - payload bytes per chunk (multipartSendCapacity())
 * @return the chunk, or nothing when there is no payload left to send or no
 * room for data
 */
constexpr std::optional<MultipartSendChunk> planMultipartSendChunk(
    size_t payloadSize, size_t offset, size_t capacity)
{
    if (capacity == 0 || offset >= payloadSize)
    {
        return std::nullopt;
    }

    const size_t remaining = payloadSize - offset;
    const bool isFirst = (offset == 0);
    const bool isLast = (remaining <= capacity);

    uint8_t flag = PLDM_RDE_MIDDLE;
    if (isFirst && isLast)
    {
        flag = PLDM_RDE_START_AND_END;
    }
    else if (isFirst)
    {
        flag = PLDM_RDE_START;
    }
    else if (isLast)
    {
        flag = PLDM_RDE_END;
    }

    return MultipartSendChunk{flag, offset, isLast ? remaining : capacity,
                              isLast};
}

} // namespace pldm::rde
