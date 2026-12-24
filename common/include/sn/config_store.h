/**
 * @file config_store.h
 * @brief Power-loss-safe persistent configuration in flash sectors 2 and 3.
 *
 * Each sector holds an append-only log of 32-byte records:
 *
 * | Off | Field          | Type   |
 * |-----|----------------|--------|
 * | 0   | magic "CFGR"   | u32    |
 * | 4   | sequence       | u32    |
 * | 8   | format version | u16    |
 * | 10  | payload length | u16    |
 * | 12  | payload        | 16 B   |
 * | 28  | CRC-32 (0..27) | u32    |
 *
 * The usable record with the highest sequence number wins. A sector is erased
 * only when the other one is full, and never while it holds the record in
 * use, so an interrupted program or erase leaves the previous configuration
 * readable. The location is fixed at compile time and cannot reach the
 * bootloader, the boot journal or the application slots.
 *
 * Calls are not reentrant; the caller serialises all flash access.
 */
#ifndef SN_CONFIG_STORE_H
#define SN_CONFIG_STORE_H

#include <stdbool.h>
#include <stdint.h>

#include "sn/flash_if.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SN_CONFIG_RECORD_SIZE    32U         /**< Bytes per record. */
#define SN_CONFIG_MAGIC          0x52474643U /**< "CFGR". */
#define SN_CONFIG_FORMAT_VERSION 1U          /**< Payload layout written by this firmware. */
#define SN_CONFIG_PAYLOAD_LEN    2U          /**< Payload bytes used by format version 1. */

/** Persistent settings. */
typedef struct {
    uint16_t period_ms; /**< Sampling period (::SN_PERIOD_MIN_MS to ::SN_PERIOD_MAX_MS). */
} sn_config_t;

/** Result of sn_config_store(). */
typedef enum {
    SN_CONFIG_OK = 0,    /**< Stored and verified, or already stored. */
    SN_CONFIG_ERR_RANGE, /**< A setting is out of range; flash was not touched. */
    SN_CONFIG_ERR_FLASH  /**< Read, erase, program or verification failed. */
} sn_config_status_t;

/** @brief Built-in settings used when flash holds no usable record. */
sn_config_t sn_config_default(void);

/** @brief True when every setting is within its allowed range. */
bool sn_config_valid(const sn_config_t *cfg);

/**
 * @brief Load the newest usable configuration.
 *
 * Records with a bad CRC, another format version or out-of-range settings are
 * skipped in favour of the next older one.
 * @param[out] cfg Stored settings, or the defaults when no record is usable.
 * @return true when a stored record was used.
 */
bool sn_config_load(const sn_flash_if_t *flash, sn_config_t *cfg);

/**
 * @brief Append @p cfg as the newest record; an unchanged configuration is not rewritten.
 *
 * On failure the previous configuration stays in effect.
 */
sn_config_status_t sn_config_store(const sn_flash_if_t *flash, const sn_config_t *cfg);

#ifdef __cplusplus
}
#endif

#endif /* SN_CONFIG_STORE_H */
