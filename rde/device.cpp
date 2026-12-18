#include "device.hpp"

#include "manager.hpp"
#include "operation_task.hpp"

#include <algorithm>
#include <fstream>
#include <regex>
#include <sstream>
#include <unordered_map>

#ifdef OEM_AMD
#include "cache_manager_dbus.hpp"
#include "rde_cache_manager.hpp"
#include "utils.hpp"

#include <sdbusplus/bus/match.hpp>
#endif

namespace pldm::rde
{
Device::Device(sdbusplus::bus::bus& bus, sdeventplus::Event& event,
               const std::string& path, pldm::InstanceIdDb* instanceIdDb,
               pldm::requester::Handler<pldm::requester::Request>* handler,
               const pldm::eid devEid, const pldm_tid_t tid,
               const pldm::UUID& uuid,
               const std::vector<std::vector<uint8_t>>& pdrPayloads) :
    EntryIfaces(bus, path.c_str()), instanceIdDb_(instanceIdDb),
    handler_(handler), bus_(bus), event_(event), tid_(tid),
    pdrPayloads_(pdrPayloads), currentState_(DeviceState::NotReady)
{
    info(
        "RDE : device Object creating device UUID:{UUID} EID:{EID} Path:{PATH}",
        "UUID", uuid, "EID", static_cast<int>(devEid), "PATH", path);

    this->eid(devEid);
    this->deviceUUID(uuid);
    this->name("Device_" + std::to_string(devEid));
    this->negotiationStatus(NegotiationStatus::NotStarted);
}

Device::~Device()
{
    info("RDE : D-Bus Device object destroyed UUID:{UUID} EID:{EID}", "UUID",
         deviceUUID(), "EID", static_cast<int>(eid()));

#ifdef OEM_AMD
    biosGetTaskUpdatedMatch_.reset();
    taskUpdatedMatch_.reset();
    cacheManager_ = nullptr;
    manager_ = nullptr;
#endif
}

void Device::refreshDeviceInfo()
{
    info("RDE : Refreshing device EID:{EID}", "EID", static_cast<int>(eid()));

    try
    {
        resourceRegistry_ = std::make_unique<ResourceRegistry>(eid(), this);
        resourceRegistry_->loadFromResourcePDR(pdrPayloads_);
        schemaResources(buildSchemaResourcesPayload());

        dictionaryManager_ =
            std::make_unique<pldm::rde::DictionaryManager>(deviceUUID());

        std::weak_ptr<Device> self;
        try
        {
            self = weak_from_this();
        }
        catch (const std::bad_weak_ptr& e)
        {
            error("Device shared_from_this() failed: Msg={MSG}", "MSG",
                  e.what());
            return;
        }

        debug(
            "RDE: Discovery sequence started for EID={EID}, use_count={COUNT}",
            "EID", static_cast<int>(eid()), "COUNT", self.use_count());

        discovSession_ = std::make_unique<DiscoverySession>(self);
        this->negotiationStatus(NegotiationStatus::InProgress);
        discovSession_->doNegotiateRedfish();
    }
    catch (const sdbusplus::exception::SdBusError& e)
    {
        error("refreshDeviceInfo D-Bus error: Msg={MSG}", "MSG", e.what());
        this->negotiationStatus(NegotiationStatus::Failed);
        return;
    }
    catch (const std::exception& e)
    {
        error("refreshDeviceInfo: Failed : Msg={MSG}", "MSG", e.what());
        this->negotiationStatus(NegotiationStatus::Failed);
        return;
    }

    std::map<std::string,
             std::variant<std::string, uint16_t, uint32_t, uint8_t>>
        changed;
    changed["Name"] = name(); // Simplified access

    deviceUpdated();
}

uint8_t Device::getEffectiveConcurrencyLimit() const
{
    uint8_t mc = metaData_.mcConcurrencySupport;
    uint8_t device = metaData_.deviceConcurrencySupport;

    // Spec requires > 0; treat 0 MC as serial (1).
    if (mc == 0)
    {
        mc = 1;
    }

    // Device value stays 0 until NegotiateRedfishParameters completes.
    if (device == 0)
    {
        return 1;
    }

    if (mc == kConcurrencyUnlimited)
    {
        return device;
    }
    if (device == kConcurrencyUnlimited)
    {
        return mc;
    }
    return std::min(mc, device);
}

size_t Device::getOutstandingOperationCount() const
{
    size_t count = 0;

    if (opSession_ && opSession_->countsTowardConcurrency() &&
        !isTerminalOpState(opSession_->getState()))
    {
        ++count;
    }

    for (const auto& session : pollingSessions_)
    {
        if (session && session->countsTowardConcurrency() &&
            session->isStatusPollActive())
        {
            ++count;
        }
    }

    return count;
}

bool Device::canStartNewOperation() const
{
    const uint8_t limit = getEffectiveConcurrencyLimit();
    if (limit == kConcurrencyUnlimited)
    {
        return true;
    }
    return getOutstandingOperationCount() < limit;
}

bool Device::startOperationSession(const OperationInfo& opInfo,
                                   bool enforceLimit)
{
    if (enforceLimit && !canStartNewOperation())
    {
        error(
            "RDE: Concurrency limit reached for EID={EID} active={ACTIVE} limit={LIMIT} (mc={MC} device={DEV}) OID={OID}",
            "EID", static_cast<int>(eid()), "ACTIVE",
            getOutstandingOperationCount(), "LIMIT",
            getEffectiveConcurrencyLimit(), "MC",
            metaData_.mcConcurrencySupport, "DEV",
            metaData_.deviceConcurrencySupport, "OID", opInfo.operationID);
        // Not emitted here: this runs inside bmcweb's StartRedfishOperation
        // call, before bmcweb has the task path and has subscribed, so it
        // would miss the signal and leave the Redfish task Running forever.
        // A plain Defer is still too early, so wait a moment.
        scheduleTaskSignal(opInfo, OpState::OperationFailed,
                           std::chrono::milliseconds(500));
        return false;
    }

    std::shared_ptr<Device> self;
    try
    {
        self = shared_from_this();
        if (!self)
        {
            error("Device::shared_from_this() returned null shared_ptr");
            return false;
        }
    }
    catch (const std::bad_weak_ptr& e)
    {
        error("Device shared_from_this() failed: Msg={MSG}", "MSG", e.what());
        return false;
    }

    try
    {
        retainPollingSession();
        opSession_ = std::make_unique<OperationSession>(self, opInfo);
        if (!opSession_)
        {
            error("OperationSession creation failed");
            return false;
        }
        opSession_->setCountsTowardConcurrency(enforceLimit);

        info(
            "RDE: Starting operation OID={OID} EID={EID} active={ACTIVE}/{LIMIT}",
            "OID", opInfo.operationID, "EID", static_cast<int>(eid()), "ACTIVE",
            getOutstandingOperationCount(), "LIMIT",
            getEffectiveConcurrencyLimit());
        opSession_->doOperationInit();
        return true;
    }
    catch (const std::exception& e)
    {
        error("OperationSession setup failed: Msg={MSG}", "MSG", e.what());
        opSession_.reset();
        return false;
    }
}

void Device::performRDEOperation(const OperationInfo& oipInfo)
{
    info("Operation Session Started");

#ifdef OEM_AMD
    if (shouldDeferOperation(oipInfo))
    {
        return;
    }
#endif

#ifdef OEM_AMD
    // Operations replayed from the cache are BMC-internal: not gated and
    // not counted. The limit applies to operations issued via Redfish.
    const bool enforceLimit = !isReplayOperation(oipInfo);
#else
    const bool enforceLimit = true;
#endif
    startOperationSession(oipInfo, enforceLimit);
}

#ifdef OEM_AMD
bool Device::shouldDeferOperation(const OperationInfo& oipInfo)
{
    if (isReplayOperation(oipInfo))
    {
        return false;
    }

    if (isReplayInProgress_)
    {
        if (canCacheOperation(oipInfo))
        {
            scheduleTaskSignal(oipInfo, cacheOperation(oipInfo, "during replay")
                                            ? OpState::OperationQueued
                                            : OpState::OperationFailed);
            return true; // Indicate that it has been deferred
        }
    }
    return false;
}

bool Device::getAPCBTokenCache(
    const OperationInfo& opInfo)
{
    if (opInfo.operationType != OperationType::READ ||
        opInfo.targetURI != SocConfigurationTokenURI)
    {
        return false;
    }

    if (!cacheManager_)
    {
        error("RDE: cacheManager_ is null, cannot serve Token GET from APCB");
        return false;
    }

    const APCBDataTableType table = cacheManager_->apcbDataTable();
    auto entryIt = table.find(deviceUUID());
    if (entryIt == table.end() || entryIt->second.empty())
    {
        info(
            "RDE: No APCBDataTable entry for UUID={UUID}, cannot serve cached Token GET",
            "UUID", deviceUUID());
        return false;
    }

    const std::string payload =
        CacheManagerObject::apcbEntryToJson(entryIt->second).dump();

    std::weak_ptr<Device> weakSelf = weak_from_this();
    const std::string taskPath = opInfo.opTaskPath;
    const uint32_t operationID = opInfo.operationID;

    deferredApcbTaskSignal_ = std::make_unique<sdeventplus::source::Defer>(
        event_, [weakSelf, taskPath, operationID,
                 payload](sdeventplus::source::EventBase&) mutable {
            auto self = weakSelf.lock();
            if (!self)
            {
                return;
            }
            self->deferredApcbTaskSignal_.reset();

            const int signalRc = emitTaskUpdatedSignal(
                self->bus_, taskPath, payload,
                static_cast<uint16_t>(OpState::OperationCompleted),
                self->getManager());
            if (signalRc != PLDM_SUCCESS)
            {
                error(
                    "RDE: Failed to emit deferred cached Token GET TaskUpdated for OID={OID}",
                    "OID", operationID);
                return;
            }

            info(
                "RDE: Served SocConfiguration Token GET from APCBDataTable (deferred), UUID={UUID}, OID={OID}",
                "UUID", self->deviceUUID(), "OID", operationID);
        });

    info(
        "RDE: Scheduling APCBDataTable Token GET response for UUID={UUID}, OID={OID}",
        "UUID", deviceUUID(), "OID", opInfo.operationID);
    return true;
}

void Device::notifyOriginalTasks(std::vector<std::string>& taskPaths,
                                 uint16_t returnCode)
{
    for (const auto& taskPath : taskPaths)
    {
        info(
            "RDE Cache Replay: Reporting replay result {CODE} to original task {PATH}",
            "CODE", opStateToString(returnCode), "PATH", taskPath);
        emitTaskUpdatedSignal(
            bus_, taskPath,
            returnCode == static_cast<uint16_t>(OpState::OperationCompleted)
                ? ""
                : "{}",
            returnCode, manager_);
    }
    taskPaths.clear();
}

void Device::scheduleTaskSignal(const OperationInfo& opInfo, OpState state,
                                std::chrono::milliseconds delay)
{
    std::weak_ptr<Device> weakSelf = weak_from_this();
    const uint32_t operationID = opInfo.operationID;
    const std::string taskPath = opInfo.opTaskPath;
    const auto code = static_cast<uint16_t>(state);

    auto emit = [weakSelf, operationID, taskPath, code]() {
        auto self = weakSelf.lock();
        if (!self)
        {
            return;
        }
        const std::string path = taskPath;
        const uint16_t returnCode = code;
        // Keep this source alive until the callback returns.
        auto node = self->deferredTaskSignals_.extract(operationID);
        emitTaskUpdatedSignal(self->bus_, path, "{}", returnCode,
                              self->getManager());
    };

    if (delay.count() == 0)
    {
        deferredTaskSignals_[operationID] =
            std::make_unique<sdeventplus::source::Defer>(
                event_, [emit](sdeventplus::source::EventBase&) { emit(); });
        return;
    }

    // A Defer fires on the next loop iteration, before bmcweb has received
    // the StartRedfishOperation reply and registered its TaskUpdated match.
    // Wait briefly so the signal is not lost.
    using Mono = sdeventplus::Clock<sdeventplus::ClockId::Monotonic>;
    deferredTaskSignals_[operationID] = std::make_unique<
        sdeventplus::source::Time<sdeventplus::ClockId::Monotonic>>(
        event_, Mono(event_).now() + delay, std::chrono::milliseconds(20),
        [emit](auto&, auto) { emit(); });
}

bool Device::isReplayOperation(const OperationInfo& opInfo) const
{
    return (currentReplayOperationId_ != 0 &&
            opInfo.operationID == currentReplayOperationId_);
}

bool Device::canCacheOperation(const OperationInfo& opInfo) const
{
    std::string processorURI = loadProcessorURI(opInfo.deviceUUID);
    if (processorURI.empty())
    {
        info(
            "RDE Cache: Device UUID={UUID} not found in rde_device_metadata.json, skipping cache",
            "UUID", opInfo.deviceUUID);
        return false;
    }

    if (opInfo.operationType == OperationType::READ &&
        opInfo.targetURI == SocConfigurationTokenURI)
    {
        return false;
    }

    // Don't cache BIOS zero length command
    if (opInfo.targetURI == SocConfigurationTokenURI &&
        opInfo.payload.empty() && opInfo.operationType == OperationType::UPDATE)
    {
        return false;
    }

    return true;
}

bool Device::cacheOperation(const OperationInfo& opInfo,
                            const std::string& context)
{
    auto& cacheManager = RDECacheManager::getInstance();
    if (!cacheManager.cacheOperation(opInfo))
    {
        error("RDE Cache: Failed to cache operation for device UUID={UUID}",
              "UUID", opInfo.deviceUUID);
        return false;
    }

    if (isReplayInProgress_)
    {
        info(
            "RDE Cache: Cached operation {CONTEXT} for device UUID={UUID}, EID={EID} (will be processed after replay completes)",
            "CONTEXT", context, "UUID", opInfo.deviceUUID, "EID", opInfo.eid);
    }
    else
    {
        info(
            "RDE Cache: Successfully cached {CONTEXT} operation for device UUID={UUID}, EID={EID}",
            "CONTEXT", context, "UUID", opInfo.deviceUUID, "EID", opInfo.eid);
    }
    return true;
}

void Device::replayCachedOperations()
{
    if (isReplayInProgress_)
    {
        return;
    }

    isReplayInProgress_ = true;

    // Setup signal match to listen for TaskUpdated signals
    if (!taskUpdatedMatch_)
    {
        std::weak_ptr<Device> weakSelf = shared_from_this();
        taskUpdatedMatch_ = std::make_unique<sdbusplus::bus::match_t>(
            bus_,
            sdbusplus::bus::match::rules::type::signal() +
                sdbusplus::bus::match::rules::member("TaskUpdated") +
                sdbusplus::bus::match::rules::interface(
                    "xyz.openbmc_project.RDE.OperationTask"),
            [weakSelf](sdbusplus::message::message& msg) {
                auto self = weakSelf.lock();
                if (!self || self->shuttingDown_)
                {
                    return;
                }

                std::string path = msg.get_path();

                // Final status of a replayed operation polled in background
                for (auto pIt = self->polledReplayOps_.begin();
                     pIt != self->polledReplayOps_.end(); ++pIt)
                {
                    if (path != "/xyz/openbmc_project/RDE/OperationTask/" +
                                    std::to_string(pIt->first))
                    {
                        continue;
                    }
                    std::map<std::string, std::variant<std::string, uint16_t>>
                        polled;
                    msg.read(polled);
                    auto rcIt = polled.find("return_code");
                    if (rcIt == polled.end())
                    {
                        return;
                    }
                    const uint16_t code = std::get<uint16_t>(rcIt->second);
                    if (code ==
                        static_cast<uint16_t>(OpState::OperationCompleted))
                    {
                        RDECacheManager::getInstance().completeOperation(
                            self->deviceUUID(), pIt->second);
                    }
                    else if (code == static_cast<uint16_t>(
                                         OpState::OperationFailed) ||
                             code ==
                                 static_cast<uint16_t>(OpState::Cancelled) ||
                             code == static_cast<uint16_t>(OpState::TimedOut))
                    {
                        RDECacheManager::getInstance().markOperationAsFailed(
                            self->deviceUUID(), pIt->second);
                    }
                    else
                    {
                        return;
                    }
                    info(
                        "RDE Cache Replay: Polled operation {OID} finished with TaskStatus={CODE}",
                        "OID", pIt->first, "CODE", opStateToString(code));
                    self->notifyOriginalTasks(
                        self->polledReplayTaskPaths_[pIt->first], code);
                    self->polledReplayTaskPaths_.erase(pIt->first);
                    self->polledReplayOps_.erase(pIt);
                    return;
                }

                if (self->currentReplayOperationId_ == 0)
                {
                    return;
                }

                std::string expectedPath =
                    "/xyz/openbmc_project/RDE/OperationTask/" +
                    std::to_string(self->currentReplayOperationId_);
                if (path != expectedPath)
                {
                    return;
                }

                // Extract return code from signal
                std::map<std::string, std::variant<std::string, uint16_t>>
                    changed;
                msg.read(changed);

                auto it = changed.find("return_code");
                if (it == changed.end())
                {
                    return;
                }

                uint16_t returnCode = std::get<uint16_t>(it->second);

                if (returnCode ==
                    static_cast<uint16_t>(OpState::OperationCompleted))
                {
                    // Success: delete cache entry
                    if (self->currentReplayTimestamp_ != 0)
                    {
                        RDECacheManager::getInstance().completeOperation(
                            self->deviceUUID(), self->currentReplayTimestamp_);
                        self->currentReplayTimestamp_ = 0;
                    }
                    info(
                        "RDE Cache Replay: Operation {OID} succeeded (TaskStatus=OperationCompleted), cache entry removed, processing next operation",
                        "OID", self->currentReplayOperationId_);
                    self->notifyOriginalTasks(self->currentReplayTaskPaths_,
                                              returnCode);

                    self->currentReplayOperationId_ = 0;
                    self->processNextCachedOperation();
                }
                else if (returnCode ==
                             static_cast<uint16_t>(OpState::OperationFailed) ||
                         returnCode ==
                             static_cast<uint16_t>(OpState::Cancelled) ||
                         returnCode == static_cast<uint16_t>(OpState::TimedOut))
                {
                    // Failure: mark as failed and continue to next
                    if (self->currentReplayTimestamp_ != 0)
                    {
                        RDECacheManager::getInstance().markOperationAsFailed(
                            self->deviceUUID(), self->currentReplayTimestamp_);
                        self->currentReplayTimestamp_ = 0;
                    }
                    info(
                        "RDE Cache Replay: Operation {OID} failed with TaskStatus={CODE}, marked as failed, processing next operation",
                        "OID", self->currentReplayOperationId_, "CODE",
                        returnCode);
                    self->notifyOriginalTasks(self->currentReplayTaskPaths_,
                                              returnCode);

                    self->currentReplayOperationId_ = 0;
                    self->processNextCachedOperation();
                }
                else if (returnCode ==
                         static_cast<uint16_t>(OpState::OperationExecuting))
                {
                    // RUNNING: continue the replay so the zero-length UPDATE
                    // releases boot; the status poll reports the final result.
                    self->polledReplayOps_[self->currentReplayOperationId_] =
                        self->currentReplayTimestamp_;
                    for (const auto& taskPath : self->currentReplayTaskPaths_)
                    {
                        info(
                            "RDE Cache Replay: Reporting replay status {CODE} to original task {PATH}",
                            "CODE", opStateToString(returnCode), "PATH",
                            taskPath);
                        emitTaskUpdatedSignal(self->bus_, taskPath, "{}",
                                              returnCode, self->manager_);
                    }
                    self->polledReplayTaskPaths_
                        [self->currentReplayOperationId_] =
                        std::move(self->currentReplayTaskPaths_);
                    self->currentReplayTaskPaths_.clear();
                    info(
                        "RDE Cache Replay: Operation {OID} accepted (RUNNING), status polled in background, processing next operation",
                        "OID", self->currentReplayOperationId_);

                    self->currentReplayOperationId_ = 0;
                    self->currentReplayTimestamp_ = 0;
                    self->processNextCachedOperation();
                }
                else
                {
                    info(
                        "RDE Cache Replay: Operation {OID} status updated to {CODE}, waiting for final state",
                        "OID", self->currentReplayOperationId_, "CODE",
                        returnCode);
                }
            });
    }

    // Failed entries from an earlier replay are retried as new operations
    RDECacheManager::getInstance().resetFailedToPending(deviceUUID());

    // Start processing the first cache entry
    processNextCachedOperation();
}

void Device::processNextCachedOperation()
{
    auto& cacheManager = RDECacheManager::getInstance();
    auto entryOpt = cacheManager.markNextPendingForProcessing(deviceUUID());

    if (!entryOpt.has_value())
    {
        // No more pending cached operations, replay is complete
        info(
            "RDE Cache Replay: All cached operations processed for UUID={UUID}, sending BIOS zero length command",
            "UUID", deviceUUID());
        currentReplayOperationId_ = 0;
        currentReplayTimestamp_ = 0;
        isReplayInProgress_ = false;
        sendBiosGetCommand();
        return;
    }

    CacheEntry entry = *entryOpt;
    currentReplayTimestamp_ = entry.timestamp;
    currentReplayTaskPaths_ = entry.taskPaths;

    info(
        "RDE Cache Replay: Replaying operation type={TYPE}, URI={URI}, payload={PAYLOAD}, timestamp={TS}",
        "TYPE", static_cast<int>(entry.operationType), "URI", entry.targetURI,
        "PAYLOAD", entry.payload, "TS", entry.timestamp);

    try
    {
        if (!manager_)
        {
            error(
                "RDE Cache Replay: Manager not set, cannot generate operation ID, stopping replay for UUID={UUID}",
                "UUID", deviceUUID());
            stopReplay();
            return;
        }

        uint32_t operationID = manager_->getNextAvailableOperationId();
        if (operationID == 0)
        {
            error(
                "RDE Cache Replay: Failed to generate operation ID (all IDs in use), stopping replay for UUID={UUID}",
                "UUID", deviceUUID());
            stopReplay();
            return;
        }

        currentReplayOperationId_ = operationID;

        OperationInfo opInfo =
            RDECacheManager::toOperationInfo(entry, operationID, eid());

        auto task = std::make_shared<OperationTask>(bus_, opInfo.opTaskPath);
        manager_->registerOperationTask(operationID, task);
        performRDEOperation(opInfo);
    }
    catch (const std::exception& e)
    {
        error(
            "RDE Cache Replay: Failed to replay operation for UUID={UUID}: {MSG}, continuing with next",
            "UUID", deviceUUID(), "MSG", e.what());

        if (currentReplayOperationId_ != 0 && manager_ != nullptr)
        {
            manager_->scheduleUnregisterOperationTask(
                currentReplayOperationId_);
        }

        // Mark failed-to-start operation as complete so we can move to next
        cacheManager.completeOperation(deviceUUID(), currentReplayTimestamp_);
        notifyOriginalTasks(currentReplayTaskPaths_,
                            static_cast<uint16_t>(OpState::OperationFailed));
        currentReplayOperationId_ = 0;
        currentReplayTimestamp_ = 0;
        processNextCachedOperation();
    }
}

void Device::stopReplay()
{
    RDECacheManager::getInstance().resetProcessingToPending(deviceUUID());
    currentReplayOperationId_ = 0;
    currentReplayTimestamp_ = 0;
    isReplayInProgress_ = false;
}

inline bool writeJsonToFile(const nlohmann::json& jsonData,
                            const std::string& filePath)
{
    try
    {
        std::ofstream outFile(filePath);
        if (!outFile.is_open())
        {
            error("RDE: Failed to open file {FILE}", "FILE", filePath);
            return false;
        }

        outFile << jsonData.dump(4) << std::endl;
        outFile.close();

        info("RDE: Successfully wrote JSON to file {FILE}", "FILE", filePath);
        return true;
    }
    catch (const std::exception& e)
    {
        error("RDE: Exception while writing JSON to file {FILE}: {ERR}",
              "FILE", filePath, "ERR", e.what());
        return false;
    }
}

inline nlohmann::json handleDeferredBindings(const std::string& bejJsonInput,
                                             const nlohmann::json& uriMapJson)
{
    std::unordered_map<int, std::string> uriMap;
    for (const auto& [key, value] : uriMapJson.items())
    {
        try
        {
            int resourceId = std::stoi(key);
            uriMap[resourceId] = value.get<std::string>();
        }
        catch (const std::exception& e)
        {
            error(
                "RDE: Invalid resource ID in uriMapJson: Key={KEY} error={ERR}",
                "KEY", key, "ERR", e.what());
        }
    }

    std::string bejJson = bejJsonInput;
    std::regex bareObjectRegex("\\{\\s*\"%L(\\d+)\"\\s*\\}");
    std::ostringstream oss1;
    std::sregex_iterator begin1(bejJson.begin(), bejJson.end(),
                                bareObjectRegex);
    std::sregex_iterator end1;
    size_t lastPos1 = 0;

    for (auto it = begin1; it != end1; ++it)
    {
        oss1 << bejJson.substr(
            lastPos1,
            static_cast<size_t>(static_cast<std::ptrdiff_t>(it->position()) -
                                static_cast<std::ptrdiff_t>(lastPos1)));

        int id = std::stoi((*it)[1]);
        auto uriIt = uriMap.find(id);
        if (uriIt != uriMap.end())
        {
            oss1 << R"({"@odata.id":")" << uriIt->second << R"("})";
        }
        else
        {
            oss1 << it->str();
        }
        lastPos1 = static_cast<size_t>(it->position() + it->length());
    }
    oss1 << bejJson.substr(lastPos1);
    bejJson = oss1.str();

    std::regex lPattern(R"(%L(\d+))");
    std::ostringstream oss2;
    std::sregex_iterator begin2(bejJson.begin(), bejJson.end(), lPattern);
    std::sregex_iterator end2;
    size_t lastPos2 = 0;

    for (auto it = begin2; it != end2; ++it)
    {
        oss2 << bejJson.substr(
            lastPos2,
            static_cast<size_t>(static_cast<std::ptrdiff_t>(it->position()) -
                                static_cast<std::ptrdiff_t>(lastPos2)));

        int id = std::stoi((*it)[1]);
        auto uriIt = uriMap.find(id);
        if (uriIt != uriMap.end())
        {
            oss2 << uriIt->second;
        }
        else
        {
            oss2 << it->str();
        }
        lastPos2 = static_cast<size_t>(it->position() + it->length());
    }
    oss2 << bejJson.substr(lastPos2);
    bejJson = oss2.str();

    bejJson = std::regex_replace(bejJson, std::regex(R"(%I(\d+))"), "$1");

    nlohmann::json jsonPayload;
    if (!bejJson.empty())
    {
        jsonPayload = nlohmann::json::parse(bejJson);
    }
    return jsonPayload;
}

void Device::handleBiosGetTaskSignal(
    sdbusplus::message::message& msg,
    uint32_t operationID,
    std::shared_ptr<std::string> payloadBuffer)
{
    if (shuttingDown_)
    {
        return;
    }

    std::map<std::string, std::variant<std::string, uint16_t>> changed;

    try
    {
        msg.read(changed);
    }
    catch (const std::exception& e)
    {
        error("RDE BIOS GET: Failed to read signal: {MSG}", "MSG",
              e.what());
        return;
    }

    std::optional<uint16_t> completionCode;

    if (auto it = changed.find("CompletionCode"); it != changed.end())
    {
        if (auto val = std::get_if<uint16_t>(&it->second))
        {
            completionCode = *val;
        }
    }
    if (!completionCode)
    {
        if (auto it = changed.find("return_code"); it != changed.end())
        {
            if (auto val = std::get_if<uint16_t>(&it->second))
            {
                completionCode = *val;
            }
        }
    }

    if (auto it = changed.find("payload"); it != changed.end())
    {
        if (auto val = std::get_if<std::string>(&it->second))
        {
            *payloadBuffer = *val;

            info("RDE BIOS GET: Payload update len={LEN} OID={OID}",
                 "LEN", payloadBuffer->size(), "OID", operationID);
        }
    }

    if (!completionCode)
    {
        return;
    }

    if (*completionCode == 7)
    {
        info("RDE BIOS GET: Completed OID={OID}", "OID", operationID);

        if (payloadBuffer->empty())
        {
            error("RDE BIOS GET: Completed but payload empty OID={OID}",
                  "OID", operationID);
        }
        else
        {
            try
            {
                nlohmann::json uriMapJson = nlohmann::json::object();

                if (!resourceRegistry_)
                {
                    error("RDE BIOS GET: resourceRegistry_ is null");
                }
                else
                {
                    const auto& resourceMap =
                        resourceRegistry_->getResourceMap();

                    for (const auto& [resourceId, info] : resourceMap)
                    {
                       uriMapJson[resourceId] = info.uri;
                    }
                }

                auto parsedPayload =
                    handleDeferredBindings(*payloadBuffer, uriMapJson);

                if (!cacheManager_)
                {
                    error(
                        "RDE BIOS GET: cacheManager_ is null, cannot update APCBDataTable");
                }
                else
                {
                    cacheManager_->updateAPCBDataTable(deviceUUID(),
                                                       parsedPayload);
                    info("RDE BIOS GET: APCBDataTable updated for UUID={UUID}",
                         "UUID", deviceUUID());
                }
            }
            catch (const std::exception& e)
            {
                error("RDE BIOS GET: Payload processing failed: {MSG}",
                      "MSG", e.what());
            }
        }

        biosGetTaskUpdatedMatch_.reset();

        sendBiosZeroLengthCommand();

        return;
    }

    info("RDE BIOS GET: Interim update OID={OID}, code={CODE}",
         "OID", operationID, "CODE", *completionCode);
}

void Device::sendBiosGetCommand()
{
    std::string processorURI = loadProcessorURI(deviceUUID());
    auto payloadBuffer = std::make_shared<std::string>();

    if (processorURI.empty())
    {
        info(
            "RDE Cache Replay: Device UUID={UUID} not found in rde_device_metadata.json, skipping BIOS zero length command",
            "UUID", deviceUUID());
        return;
    }

    if (!manager_)
    {
        error(
            "RDE Cache Replay: Manager not set, cannot send BIOS get command for UUID={UUID}",
            "UUID", deviceUUID());
        return;
    }

    try
    {
        uint32_t operationID = manager_->getNextAvailableOperationId();
        if (operationID == 0)
        {
            error(
                "RDE Cache Replay: Failed to generate operation ID for BIOS get command, UUID={UUID}",
                "UUID", deviceUUID());
            return;
        }

        OperationType operationType = OperationType::READ;
        std::string subURI = SocConfigurationTokenURI;
        std::string payload = "";
        PayloadFormatType payloadFormat = PayloadFormatType::Inline;
        EncodingFormatType encodingType = EncodingFormatType::JSON;
        std::string sessionID = manager_->getJSONSchema();
        if (sessionID.empty())
        {
            error(
                "RDE Cache Replay: Cannot find session ID for BIOS zero length command, UUID={UUID}",
                "UUID", deviceUUID());
            return;
        }

        std::string taskPathStr = "/xyz/openbmc_project/RDE/OperationTask/" +
                                  std::to_string(operationID);

        OperationInfo opInfo{operationID,   operationType, subURI,
                             deviceUUID(),  eid(),         payload,
                             payloadFormat, encodingType,  sessionID,
                             taskPathStr};

        auto task = std::make_shared<OperationTask>(bus_, opInfo.opTaskPath);
        manager_->registerOperationTask(operationID, task);


        std::weak_ptr<Device> weakSelf = shared_from_this();

        biosGetTaskUpdatedMatch_ = std::make_unique<sdbusplus::bus::match_t>(
                bus_, rdeOpTaskMatch(taskPathStr),
                [weakSelf, operationID, payloadBuffer](sdbusplus::message::message& msg) {
            auto self = weakSelf.lock();
            if (!self)
            {
                return;
            }

            self->handleBiosGetTaskSignal(msg, operationID, payloadBuffer);
        });

        if (!startOperationSession(opInfo, false))
        {
            error(
                "RDE Cache Replay: Failed to start OperationSession for BIOS GET command, UUID={UUID}",
                "UUID", deviceUUID());
            return;
        }

        info(
            "RDE Cache Replay: Sending BIOS GET command for UUID={UUID}, OperationID={OID}",
            "UUID", deviceUUID(), "OID", operationID);
    }
    catch (const std::exception& e)
    {
        error(
            "RDE Cache Replay: Failed to send BIOS GET command for UUID={UUID}: {MSG}",
           "UUID", deviceUUID(), "MSG", e.what());
    }
}

void Device::sendBiosZeroLengthCommand()
{
    // Check if UUID exists in rde_device_metadata.json
    std::string processorURI = loadProcessorURI(deviceUUID());
    if (processorURI.empty())
    {
        info(
            "RDE Cache Replay: Device UUID={UUID} not found in rde_device_metadata.json, skipping BIOS zero length command",
            "UUID", deviceUUID());
        return;
    }

    // Send BIOS zero length command when cache replay is complete
    if (!manager_)
    {
        error(
            "RDE Cache Replay: Manager not set, cannot send BIOS zero length command for UUID={UUID}",
            "UUID", deviceUUID());
        return;
    }

    try
    {
        uint32_t operationID = manager_->getNextAvailableOperationId();
        if (operationID == 0)
        {
            error(
                "RDE Cache Replay: Failed to generate operation ID for BIOS zero length command, UUID={UUID}",
                "UUID", deviceUUID());
            return;
        }

        OperationType operationType = OperationType::UPDATE;
        std::string subURI = SocConfigurationTokenURI;
        std::string payload = "";
        PayloadFormatType payloadFormat = PayloadFormatType::Inline;
        EncodingFormatType encodingType = EncodingFormatType::JSON;
        std::string sessionID = manager_->getJSONSchema();
        if (sessionID.empty())
        {
            error(
                "RDE Cache Replay: Cannot find session ID for BIOS zero length command, UUID={UUID}",
                "UUID", deviceUUID());
            return;
        }

        std::string taskPathStr = "/xyz/openbmc_project/RDE/OperationTask/" +
                                  std::to_string(operationID);

        OperationInfo opInfo{operationID,   operationType, subURI,
                             deviceUUID(),  eid(),         payload,
                             payloadFormat, encodingType,  sessionID,
                             taskPathStr};

        auto task = std::make_shared<OperationTask>(bus_, opInfo.opTaskPath);
        manager_->registerOperationTask(operationID, task);

        std::string polledOps;
        for (const auto& [polledId, ts] : polledReplayOps_)
        {
            polledOps += (polledOps.empty() ? "" : ",") +
                         std::to_string(polledId);
        }
        info(
            "RDE Cache Replay: Sending BIOS zero length command for UUID={UUID}, EID={EID}, OperationID={OID}, to release boot; operations still polled={POLLED}",
            "UUID", deviceUUID(), "EID", static_cast<int>(eid()), "OID",
            operationID, "POLLED", polledOps.empty() ? "none" : polledOps);

        if (!startOperationSession(opInfo, false))
        {
            error(
                "RDE Cache Replay: Failed to start OperationSession for BIOS zero length command, UUID={UUID}",
                "UUID", deviceUUID());
            return;
        }
    }
    catch (const std::exception& e)
    {
        error(
            "RDE Cache Replay: Failed to send BIOS zero length command for UUID={UUID}: {MSG}",
            "UUID", deviceUUID(), "MSG", e.what());
    }
}

void Device::setCacheManager(CacheManagerObject* manager)
{
    cacheManager_ = manager;
}
#endif

void Device::retainPollingSession()
{
    // Sessions that finished polling are retired, not destroyed: a response
    // to their last request may still be pending.
    for (auto it = pollingSessions_.begin(); it != pollingSessions_.end();)
    {
        if (*it && (*it)->isStatusPollActive())
        {
            ++it;
            continue;
        }
        if (*it)
        {
            retiredSessions_.push_back(std::move(*it));
        }
        it = pollingSessions_.erase(it);
    }

    if (opSession_)
    {
        if (opSession_->isStatusPollActive())
        {
            pollingSessions_.push_back(std::move(opSession_));
        }
        else
        {
            retiredSessions_.push_back(std::move(opSession_));
        }
    }

    while (retiredSessions_.size() > maxRetiredSessions)
    {
        retiredSessions_.pop_front();
    }
}

void Device::setManager(Manager* manager)
{
    manager_ = manager;
}

Manager* Device::getManager() const
{
    return manager_;
}

Metadata& Device::getMetadata()
{
    return metaData_;
}

void Device::setMetadata(const Metadata& meta)
{
    metaData_ = meta;
}

MetadataVariant Device::getMetadataField(const std::string& key) const
{
    if (key == "devProviderName")
        return metaData_.devProviderName;
    if (key == "etag")
        return metaData_.etag;
    if (key == "devConfigSignature")
        return metaData_.devConfigSignature;
    if (key == "mcMaxTransferChunkSizeBytes")
        return metaData_.mcMaxTransferChunkSizeBytes;
    if (key == "devMaxTransferChunkSizeBytes")
        return metaData_.devMaxTransferChunkSizeBytes;
    if (key == "mcConcurrencySupport")
        return metaData_.mcConcurrencySupport;
    if (key == "deviceConcurrencySupport")
        return metaData_.deviceConcurrencySupport;
    if (key == "protocolVersion")
        return metaData_.protocolVersion;
    if (key == "encoding")
        return metaData_.encoding;
    if (key == "sessionId")
        return metaData_.sessionId;
    if (key == "mcFeatureSupport")
        return metaData_.mcFeatureSupport;
    if (key == "devFeatureSupport")
        return metaData_.devFeatureSupport;
    if (key == "devCapabilities")
        return metaData_.devCapabilities;
    return std::string{};
}

void Device::setMetadataField(const std::string& key,
                              const MetadataVariant& value)
{
    try
    {
        if (key == "devProviderName")
            metaData_.devProviderName = std::get<std::string>(value);
        else if (key == "etag")
            metaData_.etag = std::get<std::string>(value);
        else if (key == "devConfigSignature")
            metaData_.devConfigSignature = std::get<uint32_t>(value);
        else if (key == "mcMaxTransferChunkSizeBytes")
            metaData_.mcMaxTransferChunkSizeBytes = std::get<uint32_t>(value);
        else if (key == "devMaxTransferChunkSizeBytes")
            metaData_.devMaxTransferChunkSizeBytes = std::get<uint32_t>(value);
        else if (key == "deviceConcurrencySupport")
            metaData_.deviceConcurrencySupport = std::get<uint8_t>(value);
        else if (key == "mcConcurrencySupport")
            metaData_.mcConcurrencySupport = std::get<uint8_t>(value);
        else if (key == "protocolVersion")
            metaData_.protocolVersion = std::get<std::string>(value);
        else if (key == "encoding")
            metaData_.encoding = std::get<std::string>(value);
        else if (key == "sessionId")
            metaData_.sessionId = std::get<std::string>(value);
        else if (key == "mcFeatureSupport")
            metaData_.mcFeatureSupport = std::get<FeatureSupport>(value);
        else if (key == "devFeatureSupport")
            metaData_.devFeatureSupport = std::get<FeatureSupport>(value);
        else if (key == "devCapabilities")
            metaData_.devCapabilities = std::get<DeviceCapabilities>(value);
        else
            error("Unknown metadata key:{KEY}", "KEY", key);
    }
    catch (const std::bad_variant_access& ex)
    {
        error("Metadata type mismatch for key {KEY}: {WHAT}", "KEY", key,
              "WHAT", ex.what());
    }
    catch (const std::exception& ex)
    {
        error("Failed to set metadata key {KEY}: {WHAT}", "KEY", key, "WHAT",
              ex.what());
    }
}

DeviceState Device::getState() const
{
    return currentState_;
}

void Device::updateState(DeviceState newState)
{
    if (newState == DeviceState::NotReady ||
        newState == DeviceState::Unreachable ||
        newState == DeviceState::Disabled)
    {
        discovSession_.reset();
        opSession_.reset();
        resourceRegistry_.reset();
        dictionaryManager_.reset();
        this->negotiationStatus(NegotiationStatus::NotStarted);
    }

    currentState_ = newState;
}

void Device::shutdown()
{
    shuttingDown_ = true;

#ifdef OEM_AMD
    biosGetTaskUpdatedMatch_.reset();
    taskUpdatedMatch_.reset();
    stopReplay();
    cacheManager_ = nullptr;
    manager_ = nullptr;
#endif

    if (opSession_)
        opSession_.reset();

    if (discovSession_)
        discovSession_.reset();
}

SchemaResourcesType Device::buildSchemaResourcesPayload() const
{
    SchemaResourcesType payload;

    if (!resourceRegistry_)
        return payload;

    const auto& resourceMap = resourceRegistry_->getResourceMap();

    for (const auto& [resourceId, info] : resourceMap)
    {
        PropertyMap entry;

        // Canonical schema keys from SchemaResourceKeys definition
        entry["subUri"] = info.uri;
        entry["schemaName"] = info.schemaName;
        entry["schemaVersion"] = info.schemaVersion;
        entry["schemaClass"] = static_cast<int64_t>(info.schemaClass);
        entry["ProposedContainingResourceName"] = info.propContainResourceName;
        entry["operations"] =
            static_cast<int64_t>(info.operations.size()); // Count for now

        // Optional/OEM extensions: placeholders (can be populated when
        // available)
        entry["OEMExtensions"] =
            std::string{}; // Replace with actual logic if applicable
        entry["Actions"] =
            std::string{}; // Replace with action serialization when added
        entry["ActionName"] =
            std::string{}; // Optional if action metadata is tracked
        entry["ActionPath"] = std::string{}; // Optional action URI

        payload[resourceId] = std::move(entry);
    }

    return payload;
}

} // namespace pldm::rde
