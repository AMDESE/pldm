#include "multipart_send.hpp"

#include "device.hpp"
#include "device_common.hpp"
#include "multipart_send_plan.hpp"

#include <libpldm/edac.h>

namespace pldm::rde
{

namespace
{
// How often the device may ask for a chunk again (CURRENT_PART) or for the
// whole payload again (FIRST_PART) before the transfer is given up.
constexpr uint8_t maxResends = 3;
} // namespace

MultipartSender::MultipartSender(std::weak_ptr<Device> device, uint8_t eid,
                                 std::vector<uint8_t> dataPayload,
                                 rde_op_id operationID, uint32_t firstHandle) :
    device_(std::move(device)), eid_(eid), operationID_(operationID),
    handle_(firstHandle), firstHandle_(firstHandle),
    dataPayload_(std::move(dataPayload))
{
    payloadChecksum_ =
        pldm_edac_crc32(dataPayload_.data(), dataPayload_.size());
}

void MultipartSender::start(std::function<void()> onComplete,
                            std::function<void(std::string)> onFailure)
{
    onComplete_ = std::move(onComplete);
    onFailure_ = std::move(onFailure);

    sendNextChunk();
}

void MultipartSender::fail(const std::string& reason)
{
    if (finished_)
    {
        return;
    }
    finished_ = true;
    if (onFailure_)
    {
        onFailure_(reason);
    }
}

void MultipartSender::sendNextChunk()
{
    auto dev = device_.lock();
    if (!dev)
    {
        fail("Device expired");
        return;
    }

    const auto& meta = dev->getMetadataField("mcMaxTransferChunkSizeBytes");
    const auto* maxChunkSizePtr = std::get_if<uint32_t>(&meta);
    if (!maxChunkSizePtr)
    {
        fail("Missing or invalid mcMaxTransferChunkSizeBytes metadata");
        return;
    }

    const auto chunk = planMultipartSendChunk(
        dataPayload_.size(), offset_, multipartSendCapacity(*maxChunkSizePtr));
    if (!chunk)
    {
        fail("No room for payload data in a chunk of " +
             std::to_string(*maxChunkSizePtr) + " bytes");
        return;
    }

    chunkLength_ = chunk->length;
    lastChunkInFlight_ = chunk->isLast;

    // The chunks are chained: each one names the handle of the next, and the
    // last one names none.
    const uint32_t nextHandle = chunk->isLast ? 0 : handle_ + 1;
    const uint32_t checksum = chunk->isLast ? payloadChecksum_ : 0;

    // A failure is reported to onFailure_ from inside.
    sendMultipartCommand(handle_, nextHandle, chunk->transferFlag,
                         dataPayload_.data() + chunk->offset, chunk->length,
                         checksum);
}

bool MultipartSender::sendMultipartCommand(
    uint32_t handle, uint32_t nextHandle, uint8_t transferFlag,
    const uint8_t* data, size_t dataLength, uint32_t checksum)
{
    auto dev = device_.lock();
    if (!dev)
    {
        fail("Device expired");
        return false;
    }
    auto instanceIdResult = dev->getInstanceIdDb().next(eid_);
    if (!instanceIdResult)
    {
        fail("Instance ID allocation failed");
        return false;
    }
    uint8_t instanceId = instanceIdResult.value();

    // The last chunk carries the checksum after its data and counts it in
    // its data length.
    const bool hasChecksum = (transferFlag == PLDM_RDE_END ||
                              transferFlag == PLDM_RDE_START_AND_END);
    const uint32_t lengthOnWire =
        static_cast<uint32_t>(dataLength) +
        (hasChecksum ? multipartSendChecksumBytes : 0);

    Request request(sizeof(pldm_msg_hdr) +
                    PLDM_RDE_MULTIPART_SEND_REQ_FIXED_BYTES + lengthOnWire);
    auto requestMsg = reinterpret_cast<pldm_msg*>(request.data());

    int rc = encode_rde_multipart_send_req(
        instanceId, handle, operationID_, transferFlag, nextHandle,
        lengthOnWire, const_cast<uint8_t*>(data), checksum, requestMsg);
    if (rc != PLDM_SUCCESS)
    {
        dev->getInstanceIdDb().free(eid_, instanceId);
        fail("Request encoding failed: rc=" + std::to_string(rc) + ", handle=" +
             std::to_string(handle) + ", flag=" + std::to_string(transferFlag) +
             ", length=" + std::to_string(lengthOnWire));
        return false;
    }

    rc = dev->getHandler()->registerRequest(
        eid_, instanceId, PLDM_RDE, PLDM_RDE_MULTIPART_SEND, std::move(request),
        [this](uint8_t, const pldm_msg* msg, size_t len) {
            this->handleSendResp(msg, len);
        });

    if (rc)
    {
        dev->getInstanceIdDb().free(eid_, instanceId);
        fail("Request registration failed");
        return false;
    }

    return true;
}

void MultipartSender::handleSendResp(const pldm_msg* respMsg, size_t rxLen)
{
    if (finished_)
    {
        return;
    }

    if (respMsg == nullptr || rxLen == 0)
    {
        fail("No response to RDEMultipartSend");
        return;
    }

    uint8_t cc = 0, transferOperation = 0;

    int rc =
        decode_rde_multipart_send_resp(respMsg, rxLen, &cc, &transferOperation);
    if (rc != PLDM_SUCCESS)
    {
        fail("Response decode failed");
        return;
    }

    if (cc != PLDM_SUCCESS)
    {
        fail("PLDM command failed: CompletionCode=" + std::to_string(cc));
        return;
    }

    switch (transferOperation)
    {
        case PLDM_XFER_COMPLETE:
            if (!lastChunkInFlight_)
            {
                fail("Device ended the transfer after " +
                     std::to_string(offset_ + chunkLength_) + " of " +
                     std::to_string(dataPayload_.size()) + " payload bytes");
                return;
            }
            finished_ = true;
            if (onComplete_)
            {
                onComplete_();
            }
            return;

        case PLDM_XFER_NEXT_PART:
            if (lastChunkInFlight_)
            {
                fail("Device asked for more data after the last chunk");
                return;
            }
            offset_ += chunkLength_;
            handle_ += 1;
            sendNextChunk();
            return;

        case PLDM_XFER_CURRENT_PART:
            if (++resends_ > maxResends)
            {
                fail("Device asked for the chunk again more than " +
                     std::to_string(maxResends) + " times");
                return;
            }
            sendNextChunk();
            return;

        case PLDM_XFER_FIRST_PART:
            if (++resends_ > maxResends)
            {
                fail("Device asked for the payload again more than " +
                     std::to_string(maxResends) + " times");
                return;
            }
            offset_ = 0;
            handle_ = firstHandle_;
            sendNextChunk();
            return;

        default:
            fail("Device aborted the transfer: TransferOperation=" +
                 std::to_string(transferOperation));
            return;
    }
}

} // namespace pldm::rde
