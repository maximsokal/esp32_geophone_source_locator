#ifndef NRF_LOG_EVENTS_H
#define NRF_LOG_EVENTS_H

#include "nrf_log_protocol.h"

typedef enum {
#define X(id, name, subsystem, severity) NRF_LOG_EVENT_##name = id,
#include "nrf_log_events.def"
#undef X
} nrf_log_event_id_t;

/*
 * Event argument table (kept beside the .def list; arguments are uint32_t):
 * Event                     arg0                                   arg1
 * BOOT                      reset-cause bits (0 if unknown)         boot-id fallback flag (0/1)
 * LOG_GENERATION_ROLLOVER   previous boot id                        new boot id
 * TWIS_INVALID_FRAME        raw message type (0 if absent)          type-specific decoder error code
 * TWIS_UNKNOWN_TYPE         raw message type                        frame length in bytes
 * SENSOR_SESSION_BUSY      active sensor request id                refused sensor request id
 * TWIS_BUSY                 raw message type                        capacity of the full work queue
 * ROLE_ASSIGNED             assigned node id                        assigned role enum
 * ROLE_LOST                 previous node id                        previous role enum
 * IMU_FAULT_SET/CLEARED     IMU fault-mask bit                      snapshot sequence
 * ENV_FAULT_SET/CLEARED     ENV fault-mask bit                      snapshot sequence
 * HEIGHT_REF_REJECTED       request id                               rejected reference-state enum
 * IMU_CAL_REJECTED          request id                               rejected calibration-state enum
 * CS_EXECUTE_FAILED         attempt id                               transport/outcome error code
 * CS_TIMEOUT                attempt id                               timeout in milliseconds
 * CS_PAIR_CONTEXT           cycle id                                 initiator:8, reflector:8, attempt:8, pair:8 (MSB first)
 * CS_TURN_DISCONNECT       cycle id                                 local window before grant in bits 24-31,
 * CS_TURN_SILENCE          cycle id                                 new reflector duty mask in bits 0-19 (both events)
 * CS_CONNECT_FAILED         attempt id                               create HCI status 0-7, callback phase 8-15
 * CS_DISCONNECT_REQUEST    attempt id                               requested HCI 0-7, phase 8-15, successful estimate 16
 * CS_DISCONNECTED           attempt id (0 if unbound)                observed HCI 0-7, callback phase 8-15
 * CS_INCOMING_DISCONNECTED  0 (reflector)                            observed HCI 0-7
 * CS_PAIR_PHASE             attempt id                               nrf_cs_pair_phase_t before timeout/error cleanup
 * CS_PAIR_COMPLETE          attempt id                               outcome bits 0-7, confidence bits 8-23
 * CS_RAS_RX                 attempt id                               bit31 error, bits16..30 ATT MTU in bytes,
 *                                                                     low16 RAS bytes or signed callback error
 * CS_RF_SIGNAL              attempt id                               signed dBm bytes: local RSSI, peer RSSI,
 *                                                                    local selected TX, peer selected TX; 127 unavailable
 * CS_RF_QUALITY             attempt id                               local unusable-tone % bits0-6, peer bits7-13,
 *                                                                    good channels bits14-20 (127 unavailable), paths21-24,
 *                                                                    NRF_CS_RF_* flags25-31; noise floor/SNR not measured
 * CS_RF_STATUS              attempt id, or reflector procedure count  paths0-3, proc abort4-7, sub abort8-11,
 *                                                                    reference dBm12-19, selected TX dBm20-27,
 *                                                                    reflector bit31; antenna hardware health unknown
 * WATCHDOG_PARTICIPANT_STALE participant enum                        allowed silence in milliseconds
 * LOG_TEST_EVENT            monotonically increasing test index      uptime in milliseconds
 * FAULT_RECORD_WORD         fault-record word index                  little-endian word value
 * BOOT_FAILED               stable boot-failure reason               raw errno
 * CS_EVENT_QUEUE_OVERFLOW   saturating queue-overflow total           event queue capacity
 * WATCHDOG_DEGRADED         watchdog arm-failure stage                raw errno
 * WATCHDOG_FEED_FAILED      watchdog channel id                       raw feed error
 * SENSOR_INIT_FAILED        sensor bit (1 BMI160, 2 BME280)           signed driver init result as uint32
 * SENSOR_SCAN_WORD0..3      scan request id                           32-bit address bitmap, word 0 covers 0x00..0x1f
 * SENSOR_SCAN_DONE          scan request id                           count or negative errno as uint32
 * SENSOR_BUS_FAULT          sensor bit (1 BMI160, 2 BME280)           nrf_sensor_bus_fault_pack(): bits 0-7 address,
 *                           8-15 cause (1 TIMEOUT, 2 IO, 3 other), 16-23 errno magnitude, 24 SDA high, 25 SCL high,
 *                           26 line levels valid, 27-31 failure count (saturated at 31); sent right after
 *                           SENSOR_INIT_FAILED for the worst failed transfer of that sensor's addresses
 * LOGGER_LATCH              nrf_logger_led_source_t of the latch    nrf_logger_led_severity_t (1 WARNING, 2 ERROR, 3 FATAL)
 *                           (the record's own boot id and uptime say when and in which boot the LED latched;
 *                           the record severity is the event class WARN, arg1 carries the latched severity)
 */

#endif
