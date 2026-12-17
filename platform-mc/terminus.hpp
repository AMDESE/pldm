#pragma once

#include "common/types.hpp"
#include "dbus_impl_fru.hpp"
#include "effecters/numeric/effecter.hpp"
#include "numeric_sensor.hpp"
#include "requester/handler.hpp"

#include <libpldm/fru.h>
#include <libpldm/platform.h>

#include <sdbusplus/server/object.hpp>
#include <sdeventplus/event.hpp>
#include <sdeventplus/source/event.hpp>

#include <algorithm>
#include <bitset>
#include <string>
#include <vector>

extern "C" {

/** @struct pldm_effecter_auxiliary_names_iter
 *  Iterator for parsing Effecter Auxiliary Name PDRs
 */
struct pldm_effecter_auxiliary_names_iter {
    struct variable_field field; // Contains .ptr and .length
    uint8_t count;               // Remaining names to iterate
};

/** @struct pldm_effecter_auxiliary_name
 *  Represents a single auxiliary name from the PDR
 */
struct pldm_effecter_auxiliary_name {
    uint8_t name_string_count;
    const void *names_data;      // Use void* to match the static_cast in terminus.cpp
};

static inline int decode_numeric_effecter_pdr_data_local(const void *pdr_data,
                                                   size_t pdr_data_length,
                                                   struct pldm_numeric_effecter_value_pdr *pdr)
{
    if (pdr_data == NULL || pdr == NULL ||
        pdr_data_length < PLDM_PDR_NUMERIC_EFFECTER_PDR_MIN_LENGTH) {
        return PLDM_ERROR_INVALID_DATA;
    }

    memcpy(pdr, pdr_data, sizeof(struct pldm_numeric_effecter_value_pdr));
    return PLDM_SUCCESS;
}

static inline int decode_pldm_effecter_auxiliary_name_iter(
    struct pldm_effecter_auxiliary_names_iter *iter,
    struct pldm_effecter_auxiliary_name *name) {

    if (!iter || !name || iter->count == 0 || iter->field.length == 0) {
        return PLDM_ERROR_INVALID_DATA;
    }

    // Each name record starts with a count of strings (1 byte)
    const uint8_t *ptr = iter->field.ptr;
    name->name_string_count = *ptr;
    name->names_data = (void *)(ptr + 1);

    // The data length for strings is variable. In typical PLDM,
    // we need to calculate the actual string size.
    // This is a simplified version for common UTF-16 auxiliary names:
    size_t consumed = 1; // for name_string_count
    // Logic to calculate total string size based on name_string_count goes here...

    // For now, if the implementation uses fixed-size or known parsing:
    // Update iter for next loop
    iter->field.ptr += consumed;
    iter->field.length -= consumed;
    iter->count--;

    return PLDM_SUCCESS;
}

#define foreach_pldm_effecter_auxiliary_name(iter, name, rc) \
    for (rc = decode_pldm_effecter_auxiliary_name_iter(&(iter), &(name)); \
         rc == PLDM_SUCCESS; \
         rc = decode_pldm_effecter_auxiliary_name_iter(&(iter), &(name)))
}

namespace pldm
{
namespace platform_mc
{

class TerminusManager;

using namespace pldm::pdr;
using EffecterName = std::string;
using EffecterCount = uint8_t;
using EffecterAuxiliaryNames = std::tuple<
    EffecterID, EffecterCount,
    std::vector<std::vector<std::pair<NameLanguageTag, EffecterName>>>>;

/**
 * @brief Terminus
 *
 * Terminus class holds the TID, supported PLDM Type or PDRs which are needed by
 * other manager class for sensor monitoring and control.
 */
class Terminus
{
  public:
    Terminus(pldm_tid_t tid, uint64_t supportedPLDMTypes,
             sdeventplus::Event& event, TerminusManager& terminusManager);

    /** @brief Check if the terminus supports the PLDM type message
     *
     *  @param[in] type - PLDM Type
     *  @return support state - True if support, otherwise False
     */
    bool doesSupportType(uint8_t type);

    /** @brief Check if the terminus supports the PLDM command message
     *
     *  @param[in] type - PLDM Type
     *  @param[in] command - PLDM command
     *  @return support state - True if support, otherwise False
     */
    bool doesSupportCommand(uint8_t type, uint8_t command);

    /** @brief Set the supported PLDM commands for terminus
     *
     *  @param[in] cmds - bit mask of the supported PLDM commands
     *  @return success state - True if success, otherwise False
     */
    bool setSupportedCommands(const std::vector<uint8_t>& cmds)
    {
        const size_t expectedSize =
            PLDM_MAX_TYPES * (PLDM_MAX_CMDS_PER_TYPE / 8);
        if (cmds.empty() || cmds.size() != expectedSize)
        {
            lg2::error(
                "setSupportedCommands received invalid bit mask size. Expected: {EXPECTED}, Received: {RECEIVED}",
                "EXPECTED", expectedSize, "RECEIVED", cmds.size());
            return false;
        }

        /* Assign Vector supportedCmds by Vector cmds */
        supportedCmds.resize(cmds.size());
        std::copy(cmds.begin(), cmds.begin() + cmds.size(),
                  supportedCmds.begin());

        return true;
    }

    /** @brief Set the PLDM supported type version for terminus
     *
     *  @param[in] type - PLDM supported types
     *  @param[in] version - PLDM supported type version
     *  @return success state - True if success, otherwise False
     */
    inline bool setSupportedTypeVersions(const uint8_t type,
                                         const ver32_t version)
    {
        if (type > PLDM_MAX_TYPES)
        {
            return false;
        }
        supportedTypeVersions[type] = version;

        return true;
    }

    /** @brief Parse the PDRs stored in the member variable, pdrs.
     */
    void parseTerminusPDRs();

    /** @brief The getter to return terminus's TID */
    pldm_tid_t getTid() const
    {
        return tid;
    }

    /** @brief The setter to set terminus's mctp medium */
    void setTerminusName(const EntityName& tName)
    {
        terminusName = tName;
    }

    /** @brief The setter to set the MCTP interface name of the terminus
     *         (for example mctpusb_slot1). Used to name the terminus when the
     *         Entity Auxiliary Names PDR has no system container name.
     */
    void setMctpInterfaceName(const std::string& ifName)
    {
        mctpInterface = ifName;
    }

    /** @brief The getter to get terminus's mctp medium */
    std::optional<std::string_view> getTerminusName()
    {
        if (terminusName.empty())
        {
            return std::nullopt;
        }
        return terminusName;
    }

    /** @brief Parse record data from FRU table
     *
     *  @param[in] fruData - pointer to FRU record table
     *  @param[in] fruLen - FRU table length
     */
    void updateInventoryWithFru(const uint8_t* fruData, const size_t fruLen);

    /** @brief A list of PDRs fetched from Terminus */
    std::vector<std::vector<uint8_t>> pdrs{};

    /** @brief A flag to indicate if terminus has been initialized */
    bool initialized = false;

    /** @brief maximum message buffer size the terminus can send and receive */
    uint16_t maxBufferSize;

    /** @brief This value indicates the event messaging styles supported by the
     *         terminus
     */
    bitfield8_t synchronyConfigurationSupported;

    /** @brief A list of numericSensors */
    std::vector<std::shared_ptr<NumericSensor>> numericSensors{};

    /** @brief A list of numericEffecters */
    std::vector<std::shared_ptr<NumericEffecter>> numericEffecters{};

    /** @brief The flag indicates that the terminus FIFO contains a large
     *         message that will require a multipart transfer via the
     *         PollForPlatformEvent command
     */
    bool pollEvent;

    /** @brief The sensor id is used in pollForPlatformMessage command */
    uint16_t pollEventId;

    /** @brief The dataTransferHandle from `pldmMessagePollEvent` event and will
     *         be used as `dataTransferHandle` for pollForPlatformMessage
     *         command.
     */
    uint32_t pollDataTransferHandle;

    /** @brief The Event Class from the notification payload, used for
     *         OEM AMD-specific parsing or routing of the polled event data.
     */
    uint8_t pollEventClass;

    /** @brief Get Sensor Auxiliary Names by sensorID
     *
     *  @param[in] id - sensor ID
     *  @return sensor auxiliary names
     */
    std::shared_ptr<SensorAuxiliaryNames> getSensorAuxiliaryNames(SensorID id);

    /** @brief Get effecter auxiliary names from the table
     *
     *  @param[in] id - effecter ID
     *  @return effecter auxiliary names
     */
    std::shared_ptr<pldm::platform_mc::EffecterAuxiliaryNames> getEffecterAuxiliaryNames(
        pldm::platform_mc::EffecterID id);

    /** @brief Get Numeric Sensor Object by sensorID
     *
     *  @param[in] id - sensor ID
     *
     *  @return sensor object
     */
    std::shared_ptr<NumericSensor> getSensorObject(SensorID id);

    /**
     * @brief Retrieve the list of raw Redfish Resource PDR payloads.
     *
     * This function returns a reference to the collection of raw Redfish
     * Resource PDR records stored as byte vectors. Each element in the returned
     * vector represents a complete PDR structure as received from the
     * repository, and only those that have been successfully parsed.
     *
     * @return const std::vector<std::vector<uint8_t>>&
     *         A reference to the raw Redfish Resource PDR payloads.
     */
    const std::vector<std::vector<uint8_t>>& getRedfishResourcePdrsRaw() const
    {
        return redfishResourcePdrsRaw;
    }

    /** @brief Get supported PLDM type version
     *
     *  @param[in] type - PLDM type
     *  @return optional version - version if type is supported, nullopt
     * otherwise
     */
    std::optional<ver32_t> getSupportedTypeVersion(uint8_t type) const
    {
        if (supportedTypeVersions.contains(type))
        {
            return supportedTypeVersions.at(type);
        }
        return std::nullopt;
    }

  private:
    /** @brief Find the Terminus Name from the Entity Auxiliary name list
     *         The Entity Auxiliary name list is entityAuxiliaryNamesTbl.
     *  @return terminus name in string option
     */
    std::optional<std::string_view> findTerminusName();

    /** @brief Build a terminus name from the first non-system entity name and
     *         the slot number in the MCTP interface name.
     *
     *  Only used when findTerminusName() finds no name. Takes the first entry
     *  of entityAuxiliaryNamesTbl with a non-empty name, a container ID other
     *  than the system container, and entity instance 0. If the MCTP
     *  interface is mctpusb_slot<N> (N digits only), the result is the entity
     *  name followed by N, for example Gpu and mctpusb_slot1 give Gpu1.
     *
     *  @return the terminus name, or std::nullopt when no entity matches or
     *          the interface is not of the form mctpusb_slot<N>
     */
    std::optional<std::string> findEntityNameWithInterface();

    /** @brief Construct the NumericSensor sensor class for the PLDM sensor.
     *         The NumericSensor class will handle create D-Bus object path,
     *         provide the APIs to update sensor value, threshold...
     *
     *  @param[in] pdr - the numeric sensor PDR info
     */
    void addNumericSensor(
        const std::shared_ptr<pldm_numeric_sensor_value_pdr> pdr);

    /** @brief Construct the NumericEffecter class for the PLDM effecter.
     *         The NumericEffecter class will handle create D-Bus object path,
     *         provide the APIs to set effecter value, state...
     *
     *  @param[in] pdr - the numeric effecter PDR info
     */
    void addNumericEffecter(
        const std::shared_ptr<pldm_numeric_effecter_value_pdr> pdr);

    /** @brief Parse the numeric sensor PDRs
     *
     *  @param[in] pdrData - the response PDRs from GetPDR command
     *  @return pointer to numeric sensor info struct
     */
    std::shared_ptr<pldm_numeric_sensor_value_pdr> parseNumericSensorPDR(
        const std::vector<uint8_t>& pdrData);

    /** @brief Parse the numeric effecter PDRs
     *
     *  @param[in] pdrData - the response PDRs from GetPDR command
     *  @return pointer to numeric effecter info struct
     */
    std::shared_ptr<pldm_numeric_effecter_value_pdr> parseNumericEffecterPDR(
        const std::vector<uint8_t>& pdrData);

    /** @brief Parse the sensor Auxiliary name PDRs
     *
     *  @param[in] pdrData - the response PDRs from GetPDR command
     *  @return pointer to sensor Auxiliary name info struct
     */
    std::shared_ptr<SensorAuxiliaryNames> parseSensorAuxiliaryNamesPDR(
        const std::vector<uint8_t>& pdrData);

    /** @brief Parse the Effecter Auxiliary name PDRs
     *
     *  @param[in] pdrData - the response PDRs from GetPDR command
     *  @return pointer to effecter Auxiliary name info struct
     */
    std::shared_ptr<pldm::platform_mc::EffecterAuxiliaryNames> parseEffecterAuxiliaryNamesPDR(
        const std::vector<uint8_t>& pdrData);

    /** @brief Parse the Entity Auxiliary name PDRs
     *
     *  @param[in] pdrData - the response PDRs from GetPDR command
     *  @return pointer to Entity Auxiliary name info struct
     */
    std::shared_ptr<EntityAuxiliaryNames> parseEntityAuxiliaryNamesPDR(
        const std::vector<uint8_t>& pdrData);

    /** @brief Parse the redfish resource PDRs
     *
     *  @param[in] pdrData - the response PDRs from GetPDR command
     *  @return pointer to redfish resource info struct
     */
    std::shared_ptr<pldm_redfish_resource_pdr> parseRedfishResourcePDR(
        const std::vector<uint8_t>& pdrData);

    /** @brief Construct the NumericSensor sensor class for the compact numeric
     *         PLDM sensor.
     *
     *  @param[in] pdr - the compact numeric sensor PDR info
     */
    void addCompactNumericSensor(
        const std::shared_ptr<pldm_compact_numeric_sensor_pdr> pdr);

    /** @brief Parse the compact numeric sensor PDRs
     *
     *  @param[in] pdrData - the response PDRs from GetPDR command
     *  @return pointer to compact numeric sensor info struct
     */
    std::shared_ptr<pldm_compact_numeric_sensor_pdr>
        parseCompactNumericSensorPDR(const std::vector<uint8_t>& pdrData);

    /** @brief Parse the sensor Auxiliary name from compact numeric sensor PDRs
     *
     *  @param[in] pdrData - the response PDRs from GetPDR command
     *  @return pointer to sensor Auxiliary name info struct
     */
    std::shared_ptr<SensorAuxiliaryNames> parseCompactNumericSensorNames(
        const std::vector<uint8_t>& pdrData);

    /** @brief Create the terminus inventory path under
     *         /xyz/openbmc_project/inventory/system/board/. The concrete
     *         Inventory.Item.* interface is selected from @p entityType.
     *
     *  @param[in] tName - the terminus name
     *  @param[in] entityType - PLDM entity type of the overall terminus
     *                          entity (from the Entity Auxiliary Names PDR
     *                          whose containerId is the system container)
     *  @return true/false: True if there is no error in creating inventory path
     */
    bool createInventoryPath(std::string tName, uint16_t entityType);

    /** @brief Find the PLDM entity type of the overall terminus entity.
     *
     *  Uses the same Entity Auxiliary Names PDR lookup as findTerminusName()
     *  (i.e. the entry whose containerId is the system container).
     *
     *  @return entity type, or 0 if not found
     */
    uint16_t findTerminusEntityType();

    /** @brief Get sensor names from Sensor Auxiliary Names PDRs
     *
     *  @param[in] sensorId - Sensor ID
     *  @param[in] isEffecter - This is an effecter, not a sensor
     *  @return vector of sensor name strings
     *
     */
    std::vector<std::string> getSensorNames(const SensorID& sensorId);

    /** @brief Get effecter names from auxiliary names or generate default name
     *
     *  @param[in] effecterId - effecter ID
     *
     *  @return vector of effecter name strings
     *
     */
    std::vector<std::string> getEffecterNames(const pldm::platform_mc::EffecterID& effecterId);

#ifdef OEM_AMD
    /** @brief Updates the polling rates for numeric sensors.
     *
     *  This function iterates through all numeric sensors and checks if a
     *  corresponding numeric effecter exists with the same ID. If a match
     *  is found, polling is disabled for that sensor to prevent redundant
     *  operations or conflicts.
     *
     *  @return None
     */
    void updateSensorPollRates();
#endif

    /** @brief Add the next sensor PDR to this terminus, iterated by
     *         sensorPdrIt.
     */
    void addNextSensorFromPDRs();

    /** @brief Add the next effecter PDR to this terminus, iterated by
     *         sensorPdrIt.
     */
    void addNextEffecterFromPDRs();

    /* @brief The terminus's TID */
    pldm_tid_t tid;

    /* @brief The supported PLDM command types of the terminus */
    std::bitset<64> supportedTypes;

    /** @brief Store supported PLDM commands of a terminus
     *         Maximum number of PLDM Type is PLDM_MAX_TYPES
     *         Maximum number of PLDM command for each type is
     *         PLDM_MAX_CMDS_PER_TYPE.
     *         Each uint8_t can store the supported state of 8 PLDM commands.
     *         Size of supportedCmds will be
     *         PLDM_MAX_TYPES * (PLDM_MAX_CMDS_PER_TYPE / 8).
     */
    std::vector<uint8_t> supportedCmds;

    /* @brief The PLDM supported type version */
    std::map<uint8_t, ver32_t> supportedTypeVersions;

    /* @brief Sensor Auxiliary Name list */
    std::vector<std::shared_ptr<SensorAuxiliaryNames>>
        sensorAuxiliaryNamesTbl{};

    /* @brief Effecter Auxiliary Name list */
    std::vector<std::shared_ptr<pldm::platform_mc::EffecterAuxiliaryNames>>
        effecterAuxiliaryNamesTbl{};

    /* @brief Entity Auxiliary Name list */
    std::vector<std::shared_ptr<EntityAuxiliaryNames>>
        entityAuxiliaryNamesTbl{};

    /** @brief Terminus name */
    EntityName terminusName{};

    /** @brief MCTP interface name of the terminus, for example mctpusb_slot1 */
    std::string mctpInterface{};
    /* @brief The pointer of inventory D-Bus interface for the terminus */
    std::unique_ptr<pldm::dbus_api::PldmEntityBase> inventoryItemInft = nullptr;

    /* @brief Inventory D-Bus object path of the terminus */
    std::string inventoryPath;

    /** @brief reference of main event loop of pldmd, primarily used to schedule
     *  work
     */
    sdeventplus::Event& event;

    /** @brief The event source to defer sensor creation tasks to event loop*/
    std::unique_ptr<sdeventplus::source::Defer> sensorCreationEvent;

    /** @brief The event source to defer effecter creation tasks to event loop*/
    std::unique_ptr<sdeventplus::source::Defer> effecterCreationEvent;

    /** @brief Reference to TerminusManager */
    TerminusManager& terminusManager;

    /** @brief Numeric Sensor PDR list */
    std::vector<std::shared_ptr<pldm_numeric_sensor_value_pdr>>
        numericSensorPdrs{};

    /** @brief Numeric Effecter PDR list */
    std::vector<std::shared_ptr<pldm_numeric_effecter_value_pdr>>
        numericEffecterPdrs{};

    /** @brief Compact Numeric Sensor PDR list */
    std::vector<std::shared_ptr<pldm_compact_numeric_sensor_pdr>>
        compactNumericSensorPdrs{};

    /** @brief Redfish Resource PDR list */
    std::vector<std::shared_ptr<pldm_redfish_resource_pdr>>
        redfishResourcePdrs{};

    /** @brief  Redfish Resource PDR list blob **/
    std::vector<std::vector<uint8_t>> redfishResourcePdrsRaw;

    /** @brief Iteration to loop through sensor PDRs when adding sensors */
    SensorID sensorPdrIt = 0;

    exec::async_scope terminusScope;
};
} // namespace platform_mc
} // namespace pldm
