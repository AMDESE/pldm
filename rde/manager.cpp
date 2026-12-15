#include "manager.hpp"

#include "device.hpp"
#include "device_common.hpp"

#include <phosphor-logging/lg2.hpp>
#include <sdbusplus/bus/match.hpp>
#include <sdbusplus/message.hpp>
#include <xyz/openbmc_project/PLDM/Event/server.hpp>

#include <algorithm>
#include <fstream>
#include <future>
#include <iomanip>
#include <iostream>
#include <string>

PHOSPHOR_LOG2_USING;

namespace pldm::rde
{

#ifdef OEM_AMD
static void persistOperationId(uint32_t operationID)
{
    uint32_t current = 0;
    std::ifstream inFile(operationIdFile);
    if (inFile.is_open())
    {
        inFile >> current;
    }

    const uint32_t toWrite = std::max(current, operationID);
    std::ofstream outFile(operationIdFile);
    if (!outFile.is_open())
    {
        error("RDE: Failed to persist operation ID to {FILE}", "FILE",
              operationIdFile);
        return;
    }

    outFile << toWrite;
    debug("RDE: Persisted operation ID {OID} to {FILE}", "OID", toWrite, "FILE",
          operationIdFile);
}
#endif

Manager::Manager(sdbusplus::bus::bus& bus, sdeventplus::Event& event,
                 pldm::InstanceIdDb* instanceIdDb,
                 pldm::requester::Handler<pldm::requester::Request>* handler) :
    sdbusplus::server::object::object<
        sdbusplus::xyz::openbmc_project::RDE::server::Manager>(
        bus, std::string(RDEManagerObjectPath).c_str()),
    instanceIdDb_(instanceIdDb), handler_(handler), bus_(bus), event_(event)
{
    bus_.request_name(DeviceServiceName.data());
    objManager_ =
        std::make_unique<sdbusplus::server::manager_t>(bus_, DeviceObjectPath);

#ifdef OEM_AMD
    // Initialize Cache Manager D-Bus object
    cacheManagerObj_ = std::make_unique<CacheManagerObject>(
        bus_, "/xyz/openbmc_project/RDE/CacheManager");
#endif

    // match for all RDEDeviceDetected signals
    signalMatch_ = std::make_unique<sdbusplus::bus::match_t>(
        bus_,
        sdbusplus::bus::match::rules::type::signal() +
            sdbusplus::bus::match::rules::member("RDEDeviceDetected") +
            sdbusplus::bus::match::rules::interface(
                "xyz.openbmc_project.PLDM.Event") +
            sdbusplus::bus::match::rules::path("/xyz/openbmc_project/pldm"),
        [this](sdbusplus::message::message& msg) {
            uint8_t signalTid = 0;
            uint8_t signalEid = 0;
            UUID devUUID;
            std::vector<std::vector<uint8_t>> pdrPayloads;

            msg.read(signalTid, signalEid, devUUID, pdrPayloads);
            info("RDE: RDEDeviceDetected UUID:{UUID} EID:{EID} TID:{TID}",
                 "UUID", devUUID, "EID", static_cast<int>(signalEid), "TID",
                 static_cast<int>(signalTid));

            auto it = eidMap_.find(signalEid);
            if (it == eidMap_.end())
            {
                this->createDeviceDbusObject(signalEid, devUUID, signalTid,
                                             pdrPayloads);
            }
#ifdef OEM_AMD
            else
            {
                auto& context = it->second;

                if (context.uuid == devUUID && context.devicePtr)
                {
                    info(
                        "RDE: Same device detected (UUID={UUID}, EID={EID}), refreshing to enable cache replay",
                        "UUID", devUUID, "EID", static_cast<int>(signalEid));

                    context.devicePtr->refreshDeviceInfo();
                }
            }
#endif
        });
}

void Manager::removeDeviceByEid(eid devEID)
{
    auto it = eidMap_.find(devEID);
    if (it == eidMap_.end())
    {
        info("removeDeviceByEid: EID {EID} not found", "EID",
             static_cast<int>(devEID));
        return;
    }

    std::shared_ptr<Device> dev = it->second.devicePtr;

    info("removeDeviceByEid: removing device EID {EID}", "EID",
         static_cast<int>(devEID));

    if (dev)
    {
        try
        {
            dev->shutdown();
        }
        catch (const std::exception& e)
        {
            error("removeDeviceByEid: shutdown exception EID {EID}: {ERR}",
                  "EID", static_cast<int>(devEID), "ERR", e.what());
        }
    }

    eidMap_.erase(it);
    dev.reset();

    info("removeDeviceByEid: removed device EID {EID}", "EID",
         static_cast<int>(devEID));
}

void Manager::createDeviceDbusObject(
    eid devEID, const UUID& devUUID, pldm_tid_t tid,
    const std::vector<std::vector<uint8_t>>& pdrPayloads)
{
    // Prevent duplicate creation for the same EID
    if (eidMap_.count(devEID))
    {
        info("Device for EID already exists. Skipping registration.");
        return;
    }

    std::string path =
        std::string(DeviceObjectPath) + "/" + std::to_string(devEID);
    std::string friendlyName = "Device_" + std::to_string(devEID);

    // Create base device
    auto devicePtr =
        std::make_shared<Device>(bus_, event_, path, instanceIdDb_, handler_,
                                 devEID, tid, devUUID, pdrPayloads);

#ifdef OEM_AMD
    devicePtr->setCacheManager(cacheManagerObj_.get());
#endif
    devicePtr->setManager(this);

    DeviceContext context;
    context.uuid = devUUID;
    context.deviceEID = devEID;
    context.tid = tid;
    context.friendlyName = friendlyName;
    context.devicePtr = devicePtr;

    info("RDE device created UUID:{UUID} EID:{EID} Path:{PATH}, Name:{NAME}",
         "UUID", devUUID, "EID", static_cast<int>(devEID), "PATH", path, "NAME",
         friendlyName);

    eidMap_[devEID] = std::move(context);

    devicePtr->refreshDeviceInfo();
}

uint32_t Manager::getNextAvailableOperationId()
{
#ifdef OEM_AMD
    uint32_t operationId = 1;
    const uint32_t startId = operationId;

    // Find the next available operation ID by checking taskMap_
    // Start from 1 and increment until we find an ID that's not in use
    while (taskMap_.find(operationId) != taskMap_.end())
    {
        operationId++;

        // Prevent infinite loop: if we've wrapped around to the start ID,
        // it means all IDs are in use (extremely unlikely in practice)
        if (operationId == 0 || operationId == startId)
        {
            error(
                "RDE: All operation IDs are in use (checked {COUNT} tasks), cannot generate new ID",
                "COUNT", taskMap_.size());
            // Return 0 as error indicator (caller should handle this)
            return 0;
        }
    }

    info(
        "RDE: Generated next available operationID={OID} (checked {COUNT} existing tasks)",
        "OID", operationId, "COUNT", taskMap_.size());

    return operationId;
#else
    return 0;
#endif
}

void Manager::registerOperationTask(uint32_t operationID,
                                    std::shared_ptr<OperationTaskIface> task)
{
    taskMap_[operationID] = task;
#ifdef OEM_AMD
    persistOperationId(operationID);
#endif
    info("RDE: Registered OperationTask with operationID={OID}", "OID",
         operationID);
}

void Manager::unregisterOperationTask(uint32_t operationID)
{
    taskUnregisterDefers_.erase(operationID);
    const auto erased = taskMap_.erase(operationID);
    if (erased != 0)
    {
        info("RDE: Unregistered OperationTask with operationID={OID}", "OID",
             operationID);
    }
}

void Manager::scheduleUnregisterOperationTask(uint32_t operationID)
{
    if (taskMap_.find(operationID) == taskMap_.end())
    {
        return;
    }

    if (taskUnregisterDefers_.find(operationID) != taskUnregisterDefers_.end())
    {
        return;
    }

    taskUnregisterDefers_.emplace(
        operationID,
        std::make_unique<sdeventplus::source::Defer>(
            event_, [this, operationID](sdeventplus::source::EventBase&) {
                unregisterOperationTask(operationID);
            }));
}

DeviceContext* Manager::getDeviceContext(eid devEID)
{
    auto it = eidMap_.find(devEID);
    if (it != eidMap_.end())
    {
        return &(it->second);
    }
    return nullptr;
}

ObjectPath Manager::startRedfishOperation(
    uint32_t operationID,
    sdbusplus::common::xyz::openbmc_project::rde::Common::OperationType
        operationType,
    std::string targetURI, std::string deviceUUID, uint8_t eid,
    std::string payload, PayloadFormatType payloadFormat,
    EncodingFormatType encodingFormat, std::string sessionId)
{
    info("RDE startRedfishOperation: UUID={UUID} EID={EID}", "UUID", deviceUUID,
         "EID", static_cast<int>(eid));

    auto it = eidMap_.find(eid);
    if (it == eidMap_.end() || !it->second.devicePtr)
    {
        error("RDE: No valid device context found for EID={EID}", "EID",
              static_cast<int>(eid));
        return ObjectPath{""};
    }

    debug("RDE: devicePtr use_count={COUNT} address={ADDR}", "COUNT",
          it->second.devicePtr.use_count(), "ADDR",
          static_cast<const void*>(it->second.devicePtr.get()));

    // Build D-Bus object path
    std::string taskPathStr =
        "/xyz/openbmc_project/RDE/OperationTask/" + std::to_string(operationID);
    ObjectPath objPath{taskPathStr};

    // Create and register D-Bus OperationTask object
    auto task = std::make_shared<OperationTask>(bus_, taskPathStr);
    registerOperationTask(operationID, task);

    // Construct minimal OperationInfo
    OperationInfo opInitInfo{
        operationID, operationType, targetURI,      deviceUUID, eid,
        payload,     payloadFormat, encodingFormat, sessionId,  taskPathStr};

    // Launch the Redfish operation. Device enforces
    // min(MCConcurrencySupport, DeviceConcurrencySupport) and emits
    // OperationFailed + CANNOT_CREATE_OPERATION when the limit is hit.
    it->second.devicePtr->performRDEOperation(opInitInfo);

    return objPath;
}

SchemaResourcesType Manager::getDeviceSchemaInfo(std::string deviceUUID)
{
    for (const auto& [eid, context] : eidMap_)
    {
        if (context.uuid == deviceUUID && context.devicePtr)
        {
            return context.devicePtr->schemaResources();
        }
    }

    // If no match found
    return {};
}

std::vector<OperationType> Manager::getSupportedOperations(
    std::string /*deviceUUID*/)
{
    // TODO: Implement supported operations retrieval
    return {};
}

} // namespace pldm::rde
