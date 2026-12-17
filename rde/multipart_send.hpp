#pragma once

extern "C"
{
#include <libpldm/base.h>
#include <libpldm/platform.h>
#include <libpldm/pldm_types.h>
#include <libpldm/rde.h>
}

#include <common/instance_id.hpp>
#include <sdeventplus/event.hpp>

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace pldm::rde
{

class Device;

/**
 * @class MultipartSender
 * @brief Sends a request payload to an RDE device in RDEMultipartSend chunks
 * (DSP0218).
 *
 * The sender walks the payload from the first byte to the last: it sends one
 * chunk, waits for the device's response and sends the next one. The first
 * chunk carries the SendDataTransferHandle of the RDEOperationInit request,
 * the last one the CRC-32 of the whole payload. The sender reports when the
 * device has taken the whole payload, or why it stopped.
 */
class MultipartSender
{
  public:
    /**
     * @brief Construct a multipart sender instance.
     * @param device Reference to target device.
     * @param eid Device endpoint ID.
     * @param dataPayload The request payload data.
     * @param operationID The operation the payload belongs to.
     * @param firstHandle SendDataTransferHandle of the RDEOperationInit
     * request, used as the DataTransferHandle of the first chunk.
     */
    MultipartSender(std::weak_ptr<Device> device, uint8_t eid,
                    std::vector<uint8_t> dataPayload, rde_op_id operationID,
                    uint32_t firstHandle);

    /**
     * @brief Send the payload, starting with the first chunk.
     * @param onComplete Called once the device has taken the last chunk.
     * @param onFailure Called once with the reason when the payload cannot be
     * sent or the device refuses it. Nothing is sent after that.
     */
    void start(std::function<void()> onComplete,
               std::function<void(std::string)> onFailure);

  private:
    /** @brief Send the chunk that starts at offset_. */
    void sendNextChunk();

    /**
     * @brief Encode and register one RDEMultipartSend request.
     * @param handle DataTransferHandle of this chunk.
     * @param nextHandle NextDataTransferHandle (0 on the last chunk).
     * @param transferFlag Chunk flag (START, MIDDLE, END, START_AND_END).
     * @param data First payload byte of the chunk.
     * @param dataLength Payload bytes of the chunk, without the checksum.
     * @param checksum CRC-32 of the payload, sent with the last chunk only.
     * @return True when the request is registered.
     */
    bool sendMultipartCommand(uint32_t handle, uint32_t nextHandle,
                              uint8_t transferFlag, const uint8_t* data,
                              size_t dataLength, uint32_t checksum);

    /**
     * @brief Handle a PLDM RDE multipart response message.
     * @param respMsg Pointer to the raw PLDM response.
     * @param rxLen Length of the response buffer.
     */
    void handleSendResp(const pldm_msg* respMsg, size_t rxLen);

    /** @brief Stop the transfer and report the reason once. */
    void fail(const std::string& reason);

    std::weak_ptr<Device> device_; // Target device abstraction.
    uint8_t eid_;                  // Device endpoint ID.
    rde_op_id operationID_;        // Operation the payload belongs to.
    uint32_t handle_;              // DataTransferHandle of the chunk in flight.
    uint32_t firstHandle_;         // DataTransferHandle of the first chunk.
    size_t offset_ = 0;            // Payload bytes sent and taken so far.
    size_t chunkLength_ = 0;       // Payload bytes of the chunk in flight.
    bool lastChunkInFlight_ = false; // The chunk in flight ends the payload.
    bool finished_ = false;          // Completed or failed: nothing more to do.
    uint8_t resends_ = 0;          // Chunks or payload the device asked again.
    uint32_t payloadChecksum_ = 0; // CRC-32 of dataPayload_.

    std::vector<uint8_t> dataPayload_;           // Outbound payload data.

    std::function<void()> onComplete_;           // Completion callback.
    std::function<void(std::string)> onFailure_; // Error callback.
};

} // namespace pldm::rde
