/**
 * @file config_store.c
 * @brief Two-sector, append-only configuration log.
 */
#include "sn/config_store.h"

#include <string.h>

#include "sn/crc.h"
#include "sn/flash_layout.h"
#include "sn/le.h"
#include "sn/proto_ids.h"

#define SECTOR_COUNT 2U
#define OFF_SEQ      4U
#define OFF_VERSION  8U
#define OFF_LENGTH   10U
#define OFF_PAYLOAD  12U
#define OFF_CRC      28U

_Static_assert(SN_CONFIG_ADDR >= (SN_JOURNAL_ADDR + SN_JOURNAL_SIZE), "config overlaps the boot journal");
_Static_assert((SN_CONFIG_ADDR + (SECTOR_COUNT * SN_CONFIG_SECTOR_SIZE)) <= SN_SLOT_A_ADDR,
               "config overlaps the application slots");
_Static_assert((SN_CONFIG_SECTOR_SIZE % SN_CONFIG_RECORD_SIZE) == 0U, "records must fill a sector exactly");

/* What a scan of both sectors found. */
typedef struct {
    bool read_ok;                   /* Every record could be read. */
    bool any;                       /* At least one intact record (usable or not). */
    uint32_t newest_seq;            /* Highest sequence number of the intact records. */
    uint32_t newest_sector;         /* Sector holding it. */
    bool found;                     /* At least one usable record. */
    uint32_t seq;                   /* Highest sequence number of the usable records. */
    uint32_t sector;                /* Sector holding it. */
    sn_config_t cfg;                /* Its settings. */
    uint32_t used[SECTOR_COUNT];    /* Offset after the last non-blank record. */
} scan_result_t;

static uint32_t sector_addr(uint32_t sector)
{
    return SN_CONFIG_ADDR + (sector * SN_CONFIG_SECTOR_SIZE);
}

/* Serial number comparison, so the counter may wrap. */
static bool seq_is_newer(uint32_t a, uint32_t b)
{
    const uint32_t distance = a - b;
    return (distance != 0U) && (distance < 0x80000000U);
}

static bool record_is_blank(const uint8_t rec[SN_CONFIG_RECORD_SIZE])
{
    for (uint32_t i = 0U; i < SN_CONFIG_RECORD_SIZE; ++i) {
        if (rec[i] != 0xFFU) {
            return false;
        }
    }
    return true;
}

static bool record_is_intact(const uint8_t rec[SN_CONFIG_RECORD_SIZE])
{
    return (sn_le_get32(rec) == SN_CONFIG_MAGIC) && (sn_crc32(rec, OFF_CRC) == sn_le_get32(&rec[OFF_CRC]));
}

static void encode_record(const sn_config_t *cfg, uint32_t seq, uint8_t rec[SN_CONFIG_RECORD_SIZE])
{
    (void)memset(rec, 0, SN_CONFIG_RECORD_SIZE);
    sn_le_put32(rec, SN_CONFIG_MAGIC);
    sn_le_put32(&rec[OFF_SEQ], seq);
    sn_le_put16(&rec[OFF_VERSION], SN_CONFIG_FORMAT_VERSION);
    sn_le_put16(&rec[OFF_LENGTH], SN_CONFIG_PAYLOAD_LEN);
    sn_le_put16(&rec[OFF_PAYLOAD], cfg->period_ms);
    sn_le_put32(&rec[OFF_CRC], sn_crc32(rec, OFF_CRC));
}

/* Extract the settings of an intact record; false when this firmware cannot use them. */
static bool decode_settings(const uint8_t rec[SN_CONFIG_RECORD_SIZE], sn_config_t *cfg)
{
    if ((sn_le_get16(&rec[OFF_VERSION]) != SN_CONFIG_FORMAT_VERSION) ||
        (sn_le_get16(&rec[OFF_LENGTH]) != SN_CONFIG_PAYLOAD_LEN)) {
        return false;
    }
    cfg->period_ms = sn_le_get16(&rec[OFF_PAYLOAD]);
    return sn_config_valid(cfg);
}

static void scan_record(const uint8_t rec[SN_CONFIG_RECORD_SIZE], uint32_t sector, scan_result_t *r)
{
    if (!record_is_intact(rec)) {
        return;
    }
    const uint32_t seq = sn_le_get32(&rec[OFF_SEQ]);
    if (!r->any || seq_is_newer(seq, r->newest_seq)) {
        r->any = true;
        r->newest_seq = seq;
        r->newest_sector = sector;
    }
    sn_config_t cfg;
    if (decode_settings(rec, &cfg) && (!r->found || seq_is_newer(seq, r->seq))) {
        r->found = true;
        r->seq = seq;
        r->sector = sector;
        r->cfg = cfg;
    }
}

/* Every record is visited: a torn write or erase may leave gaps before valid data. */
static void scan(const sn_flash_if_t *flash, scan_result_t *r)
{
    (void)memset(r, 0, sizeof(*r));
    r->read_ok = true;
    for (uint32_t sector = 0U; sector < SECTOR_COUNT; ++sector) {
        for (uint32_t offset = 0U; offset < SN_CONFIG_SECTOR_SIZE; offset += SN_CONFIG_RECORD_SIZE) {
            uint8_t rec[SN_CONFIG_RECORD_SIZE];
            if (!flash->read(flash->ctx, sector_addr(sector) + offset, rec, sizeof(rec))) {
                r->read_ok = false;
            } else if (!record_is_blank(rec)) {
                r->used[sector] = offset + SN_CONFIG_RECORD_SIZE;
                scan_record(rec, sector, r);
            } else {
                /* Blank record: nothing to do. */
            }
        }
    }
}

sn_config_t sn_config_default(void)
{
    const sn_config_t cfg = {SN_PERIOD_DEFAULT_MS};
    return cfg;
}

bool sn_config_valid(const sn_config_t *cfg)
{
    return (cfg->period_ms >= SN_PERIOD_MIN_MS) && (cfg->period_ms <= SN_PERIOD_MAX_MS);
}

bool sn_config_load(const sn_flash_if_t *flash, sn_config_t *cfg)
{
    scan_result_t r;
    scan(flash, &r);
    *cfg = r.found ? r.cfg : sn_config_default();
    return r.found;
}

sn_config_status_t sn_config_store(const sn_flash_if_t *flash, const sn_config_t *cfg)
{
    if (!sn_config_valid(cfg)) {
        return SN_CONFIG_ERR_RANGE;
    }
    scan_result_t r;
    scan(flash, &r);
    if (!r.read_ok) {
        /* An unreadable record might be the newest one: do not risk erasing it. */
        return SN_CONFIG_ERR_FLASH;
    }
    if (r.found && (r.seq == r.newest_seq) && (r.cfg.period_ms == cfg->period_ms)) {
        return SN_CONFIG_OK;
    }

    /* Append next to the record in use; move to the other sector when there is no room. */
    uint32_t sector = r.found ? r.sector : r.newest_sector;
    uint32_t offset = r.used[sector];
    if (!r.any || (offset >= SN_CONFIG_SECTOR_SIZE)) {
        /* Erase even if it reads blank: an interrupted erase can leave marginal cells. */
        sector = r.any ? (1U - sector) : 0U;
        offset = 0U;
        if (!flash->erase(flash->ctx, sector_addr(sector), SN_CONFIG_SECTOR_SIZE)) {
            return SN_CONFIG_ERR_FLASH;
        }
    }

    uint8_t rec[SN_CONFIG_RECORD_SIZE];
    uint8_t check[SN_CONFIG_RECORD_SIZE];
    encode_record(cfg, r.any ? (r.newest_seq + 1U) : 1U, rec);
    const uint32_t addr = sector_addr(sector) + offset;
    const bool ok = flash->program(flash->ctx, addr, rec, sizeof(rec)) &&
                    flash->read(flash->ctx, addr, check, sizeof(check)) && (memcmp(rec, check, sizeof(rec)) == 0);
    return ok ? SN_CONFIG_OK : SN_CONFIG_ERR_FLASH;
}
