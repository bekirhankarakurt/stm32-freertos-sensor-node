/**
 * @file test_config.cpp
 * @brief Persistent configuration store: records, sector rotation, validation and power loss at every step.
 */
#include <algorithm>
#include <cstdint>
#include <memory>
#include <vector>

#include "sn/config_store.h"
#include "sn/crc.h"
#include "sn/flash_geometry.h"
#include "sn/flash_layout.h"
#include "sn/flash_sim.h"
#include "sn/le.h"
#include "sn/proto_ids.h"
#include "sn_test.hpp"

namespace {

constexpr std::uint32_t kSector0 = SN_CONFIG_ADDR;
constexpr std::uint32_t kSector1 = SN_CONFIG_ADDR + SN_CONFIG_SECTOR_SIZE;
constexpr std::uint32_t kRegionSize = 2U * SN_CONFIG_SECTOR_SIZE;
constexpr std::uint32_t kPerSector = SN_CONFIG_SECTOR_SIZE / SN_CONFIG_RECORD_SIZE;
constexpr std::uint32_t kNoCut = 0xFFFFFFFFU;
constexpr std::uint32_t kEraseChunk = 1024U;
constexpr std::uint8_t kGuard = 0x5AU;

/**
 * Flash simulator with a power switch. Programming advances one byte per step
 * and erasing one chunk per step; the step in which power fails is applied
 * only partially, and every later access fails until power returns.
 */
struct Rig {
    std::unique_ptr<sn_flash_sim_t> sim{new sn_flash_sim_t};
    sn_flash_if_t inner{};
    sn_flash_if_t flash{};
    std::uint32_t steps{0U};
    std::uint32_t cut_at{kNoCut};
    std::uint8_t torn_mask{0xFFU}; /* bits of the torn step left at their old (program) or erased (erase) value */
    bool powered{true};
    bool in_bounds{true};
    bool fail_read{false};
    bool fail_erase{false};

    Rig()
    {
        sn_flash_sim_init(sim.get());
        std::fill(sim->mem, sim->mem + (SN_CONFIG_ADDR - SN_FLASH_BASE), kGuard);
        std::fill(sim->mem + (SN_CONFIG_ADDR - SN_FLASH_BASE) + kRegionSize, sim->mem + SN_FLASH_SIM_SIZE, kGuard);
        inner = sn_flash_sim_if(sim.get());
        flash = sn_flash_if_t{this, read, program, erase};
    }

    std::uint8_t* at(std::uint32_t addr) { return &sim->mem[addr - SN_FLASH_BASE]; }

    std::vector<std::uint8_t> region() { return std::vector<std::uint8_t>(at(kSector0), at(kSector0) + kRegionSize); }

    void set_region(const std::vector<std::uint8_t>& data) { std::copy(data.begin(), data.end(), at(kSector0)); }

    /** Nothing outside the two config sectors was requested or changed. */
    bool others_untouched()
    {
        const auto is_guard = [](std::uint8_t b) { return b == kGuard; };
        return in_bounds && std::all_of(sim->mem, at(kSector0), is_guard) &&
               std::all_of(at(kSector0) + kRegionSize, sim->mem + SN_FLASH_SIM_SIZE, is_guard);
    }

    void restore_power()
    {
        powered = true;
        cut_at = kNoCut;
        steps = 0U;
    }

    bool step()
    {
        powered = powered && (steps < cut_at);
        ++steps;
        return powered;
    }

    void check_bounds(std::uint32_t addr, std::size_t len)
    {
        in_bounds = in_bounds && (addr >= kSector0) && (len <= kRegionSize) &&
                    ((addr - kSector0) <= (kRegionSize - len));
    }

    static bool read(void* ctx, std::uint32_t addr, std::uint8_t* dst, std::size_t len)
    {
        Rig& r = *static_cast<Rig*>(ctx);
        return r.powered && !r.fail_read && r.inner.read(r.inner.ctx, addr, dst, len);
    }

    static bool program(void* ctx, std::uint32_t addr, const std::uint8_t* src, std::size_t len)
    {
        Rig& r = *static_cast<Rig*>(ctx);
        r.check_bounds(addr, len);
        for (std::uint32_t i = 0U; (i < len) && r.powered && r.in_bounds; ++i) {
            if (!r.step()) {
                std::uint8_t& cell = *r.at(addr + i);
                cell = static_cast<std::uint8_t>(cell & (src[i] | r.torn_mask));
                return false;
            }
            if (!r.inner.program(r.inner.ctx, addr + i, &src[i], 1U)) {
                return false;
            }
        }
        return r.powered && r.in_bounds;
    }

    static bool erase(void* ctx, std::uint32_t addr, std::uint32_t len)
    {
        Rig& r = *static_cast<Rig*>(ctx);
        r.check_bounds(addr, len);
        if (!r.powered || !r.in_bounds || r.fail_erase) {
            return false;
        }
        for (std::uint32_t off = 0U; off < len; off += kEraseChunk) {
            const bool complete = r.step();
            const std::uint8_t raised = complete ? static_cast<std::uint8_t>(0xFFU) : r.torn_mask;
            for (std::uint32_t i = 0U; i < kEraseChunk; ++i) {
                std::uint8_t& cell = *r.at(addr + off + i);
                cell = static_cast<std::uint8_t>(cell | raised);
            }
            if (!complete) {
                return false;
            }
        }
        return r.inner.erase(r.inner.ctx, addr, len);
    }

    bool save(std::uint16_t period)
    {
        const sn_config_t cfg{period};
        return sn_config_store(&flash, &cfg) == SN_CONFIG_OK;
    }

    /** Stored period, or 0 when the defaults were returned. */
    std::uint16_t stored()
    {
        sn_config_t cfg{};
        return sn_config_load(&flash, &cfg) ? cfg.period_ms : static_cast<std::uint16_t>(0U);
    }

    /** Place a record with a correct CRC and arbitrary contents. */
    void put(std::uint32_t addr, std::uint32_t seq, std::uint16_t version, std::uint16_t length, std::uint16_t period)
    {
        std::uint8_t* rec = at(addr);
        std::fill(rec, rec + SN_CONFIG_RECORD_SIZE, static_cast<std::uint8_t>(0U));
        sn_le_put32(&rec[0], SN_CONFIG_MAGIC);
        sn_le_put32(&rec[4], seq);
        sn_le_put16(&rec[8], version);
        sn_le_put16(&rec[10], length);
        sn_le_put16(&rec[12], period);
        sn_le_put32(&rec[28], sn_crc32(rec, 28U));
    }

    void put(std::uint32_t addr, std::uint32_t seq, std::uint16_t period)
    {
        put(addr, seq, SN_CONFIG_FORMAT_VERSION, SN_CONFIG_PAYLOAD_LEN, period);
    }
};

std::uint16_t period_for(std::uint32_t i)
{
    return static_cast<std::uint16_t>(SN_PERIOD_MIN_MS + (i % 900U));
}

/**
 * Interrupt "save 777" at every step, starting from @p before. The previous
 * value (0 = defaults) or the new one must load, and the next save must work.
 */
void cut_everywhere(const std::vector<std::uint8_t>& before, std::uint16_t previous, bool expect_erase)
{
    Rig r;
    r.set_region(before);
    CHECK_EQ(r.stored(), previous);
    CHECK(r.save(777U));
    const std::uint32_t total = r.steps;
    CHECK_EQ(total, SN_CONFIG_RECORD_SIZE + (expect_erase ? (SN_CONFIG_SECTOR_SIZE / kEraseChunk) : 0U));

    const std::uint8_t masks[] = {0xFFU, 0xF0U, 0x55U, 0x00U};
    for (const std::uint8_t mask : masks) {
        for (std::uint32_t cut = 0U; cut < total; ++cut) {
            r.restore_power();
            r.set_region(before);
            r.torn_mask = mask;
            r.cut_at = cut;
            CHECK(!r.save(777U));
            CHECK(!r.powered);

            r.restore_power();
            const std::uint16_t now = r.stored();
            CHECK((now == previous) || ((now == 777U) && (cut == (total - 1U))));
            CHECK(r.save(555U));
            CHECK_EQ(r.stored(), 555U);
        }
    }
    CHECK(r.others_untouched());
}

}  // namespace

TEST(config_region_is_sectors_2_and_3)
{
    CHECK_EQ(sn_flash_sector_of(kSector0), 2);
    CHECK_EQ(sn_flash_sector_of(kSector1), 3);
    CHECK_EQ(sn_flash_sector_base(2), kSector0);
    CHECK_EQ(sn_flash_sector_base(3), kSector1);
    CHECK_EQ(sn_flash_sector_size(2), SN_CONFIG_SECTOR_SIZE);
    CHECK_EQ(sn_flash_sector_size(3), SN_CONFIG_SECTOR_SIZE);
}

TEST(config_blank_or_garbage_flash_returns_defaults)
{
    const std::uint8_t fills[] = {0xFFU, 0x00U, 0xA5U};
    for (const std::uint8_t fill : fills) {
        Rig r;
        r.set_region(std::vector<std::uint8_t>(kRegionSize, fill));
        sn_config_t cfg{1U};
        CHECK(!sn_config_load(&r.flash, &cfg));
        CHECK_EQ(cfg.period_ms, SN_PERIOD_DEFAULT_MS);
        CHECK(sn_config_valid(&cfg));
        CHECK(r.save(200U));
        CHECK_EQ(r.stored(), 200U);
        CHECK(r.others_untouched());
    }
}

TEST(config_store_appends_and_skips_unchanged)
{
    Rig r;
    CHECK(r.save(50U));
    CHECK(r.save(60U));
    CHECK_EQ(r.stored(), 60U);
    CHECK_EQ(r.sim->erase_count, 1U);
    const auto before = r.region();
    CHECK(r.save(60U));
    CHECK(r.region() == before);
    CHECK(r.save(50U));
    CHECK_EQ(r.stored(), 50U);
    CHECK_EQ(r.sim->erase_count, 1U);
}

TEST(config_store_rejects_out_of_range)
{
    Rig r;
    CHECK(r.save(SN_PERIOD_MIN_MS));
    CHECK(r.save(SN_PERIOD_MAX_MS));
    const auto before = r.region();
    const std::uint16_t bad[] = {0U, SN_PERIOD_MIN_MS - 1U, SN_PERIOD_MAX_MS + 1U, 0xFFFFU};
    for (const std::uint16_t period : bad) {
        const sn_config_t cfg{period};
        CHECK(!sn_config_valid(&cfg));
        CHECK_EQ(sn_config_store(&r.flash, &cfg), SN_CONFIG_ERR_RANGE);
    }
    CHECK(r.region() == before);
    CHECK_EQ(r.stored(), SN_PERIOD_MAX_MS);
}

TEST(config_sectors_alternate_when_full)
{
    Rig r;
    for (std::uint32_t i = 0U; i < (3U * kPerSector) + 5U; ++i) {
        CHECK(r.save(period_for(i)));
        CHECK_EQ(r.stored(), period_for(i));
    }
    CHECK_EQ(r.sim->erase_count, 4U);
    CHECK(r.others_untouched());
}

TEST(config_survives_power_loss_at_every_step)
{
    /* First save ever: only the defaults can be lost. */
    cut_everywhere(std::vector<std::uint8_t>(kRegionSize, 0xFFU), 0U, true);

    Rig r;
    CHECK(r.save(period_for(0U)));
    cut_everywhere(r.region(), period_for(0U), false);

    /* Sector 0 full, sector 1 blank. */
    for (std::uint32_t i = 1U; i < kPerSector; ++i) {
        CHECK(r.save(period_for(i)));
    }
    cut_everywhere(r.region(), period_for(kPerSector - 1U), true);

    /* Sector 1 full, sector 0 holds older records. */
    for (std::uint32_t i = kPerSector; i < (2U * kPerSector); ++i) {
        CHECK(r.save(period_for(i)));
    }
    cut_everywhere(r.region(), period_for((2U * kPerSector) - 1U), true);
}

TEST(config_survives_repeated_power_loss)
{
    Rig r;
    CHECK(r.save(321U));
    /* More torn appends than one sector can hold, so rotation is interrupted as well. */
    for (std::uint32_t i = 0U; i < (2U * kPerSector); ++i) {
        r.restore_power();
        r.torn_mask = 0x0FU;
        r.cut_at = i % (SN_CONFIG_RECORD_SIZE - 1U);
        CHECK(!r.save(654U));
        r.restore_power();
        CHECK_EQ(r.stored(), 321U);
    }
    CHECK(r.save(654U));
    CHECK_EQ(r.stored(), 654U);
    CHECK(r.others_untouched());
}

TEST(config_any_flipped_bit_falls_back_to_previous)
{
    Rig r;
    CHECK(r.save(300U));
    CHECK(r.save(400U));
    std::uint8_t* newest = r.at(kSector0 + SN_CONFIG_RECORD_SIZE);
    for (std::uint32_t bit = 0U; bit < (SN_CONFIG_RECORD_SIZE * 8U); ++bit) {
        const auto flip = static_cast<std::uint8_t>(1U << (bit % 8U));
        newest[bit / 8U] = static_cast<std::uint8_t>(newest[bit / 8U] ^ flip);
        CHECK_EQ(r.stored(), 300U);
        newest[bit / 8U] = static_cast<std::uint8_t>(newest[bit / 8U] ^ flip);
    }
    CHECK_EQ(r.stored(), 400U);
}

TEST(config_unusable_records_are_skipped)
{
    Rig r;
    const std::uint32_t second = kSector0 + SN_CONFIG_RECORD_SIZE;
    r.put(kSector0, 1U, 250U);
    r.put(second, 2U, SN_PERIOD_MIN_MS - 1U);
    CHECK_EQ(r.stored(), 250U);
    r.put(second, 2U, SN_PERIOD_MAX_MS + 1U);
    CHECK_EQ(r.stored(), 250U);
    r.put(second, 2U, SN_CONFIG_FORMAT_VERSION + 1U, SN_CONFIG_PAYLOAD_LEN, 500U);
    CHECK_EQ(r.stored(), 250U);
    r.put(second, 2U, SN_CONFIG_FORMAT_VERSION, SN_CONFIG_PAYLOAD_LEN + 1U, 500U);
    CHECK_EQ(r.stored(), 250U);

    /* A new record must outrank the skipped one, even when the value is unchanged. */
    CHECK(r.save(250U));
    CHECK_EQ(sn_le_get32(r.at(second + SN_CONFIG_RECORD_SIZE + 4U)), 3U);
    CHECK_EQ(r.stored(), 250U);
}

TEST(config_only_unusable_records_give_defaults_without_erasing)
{
    Rig r;
    r.put(kSector1, 7U, SN_CONFIG_FORMAT_VERSION + 1U, 8U, 500U);
    CHECK_EQ(r.stored(), 0U);
    CHECK(r.save(120U));
    CHECK_EQ(r.sim->erase_count, 0U);
    CHECK_EQ(sn_le_get32(r.at(kSector1 + SN_CONFIG_RECORD_SIZE + 4U)), 8U);
    CHECK_EQ(r.stored(), 120U);
}

TEST(config_sequence_number_wraps)
{
    Rig r;
    r.put(kSector0, 0xFFFFFFFFU, 250U);
    CHECK(r.save(260U));
    CHECK_EQ(sn_le_get32(r.at(kSector0 + SN_CONFIG_RECORD_SIZE + 4U)), 0U);
    CHECK_EQ(r.stored(), 260U);
    CHECK(r.save(270U));
    CHECK_EQ(r.stored(), 270U);
}

TEST(config_flash_errors_are_reported)
{
    Rig r;
    const sn_config_t cfg{90U};
    r.fail_erase = true;
    CHECK_EQ(sn_config_store(&r.flash, &cfg), SN_CONFIG_ERR_FLASH);
    r.fail_erase = false;
    CHECK(r.save(80U));

    r.sim->fail_after = 10U;
    CHECK_EQ(sn_config_store(&r.flash, &cfg), SN_CONFIG_ERR_FLASH);
    CHECK_EQ(r.stored(), 80U);

    const auto before = r.region();
    r.fail_read = true;
    CHECK_EQ(sn_config_store(&r.flash, &cfg), SN_CONFIG_ERR_FLASH);
    sn_config_t loaded{};
    CHECK(!sn_config_load(&r.flash, &loaded));
    CHECK_EQ(loaded.period_ms, SN_PERIOD_DEFAULT_MS);
    r.fail_read = false;
    CHECK(r.region() == before);

    CHECK(r.save(90U));
    CHECK_EQ(r.stored(), 90U);
}

SN_TEST_MAIN()
