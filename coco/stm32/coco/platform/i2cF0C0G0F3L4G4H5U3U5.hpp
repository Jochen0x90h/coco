#pragma once

// do not include directly, use #include <coco/platform/i2c.hpp>

#include "dma.hpp"
#include <coco/enum.hpp>
#include <coco/div.hpp>
#include <coco/Frequency.hpp>
#include <coco/Time.hpp>


namespace coco {

/// @brief I2C Helpers.
/// G4 https://www.st.com/en/microcontrollers-microprocessors/stm32g4-series/documentation.html Section 39
/// H503 https://www.st.com/en/microcontrollers-microprocessors/stm32h5-series/documentation.html Section 34
/// H5 https://www.st.com/en/microcontrollers-microprocessors/stm32h5-series/documentation.html Section 48
/// U3 https://www.st.com/en/microcontrollers-microprocessors/stm32u3-series/documentation.html Section 45
namespace i2c {

/// @brief Configuration (CR1 register).
enum class Config : uint32_t {
    NONE = 0,

    // default configuration: only controller (master) mode
    DEFAULT = 0,

    // enable hardware byte control in target (slave) mode
    TARGET_BYTE_CONTROL = I2C_CR1_SBC,

    // disable clock stretching, only target (slave) mode
    NO_STRETCH = I2C_CR1_NOSTRETCH,
};
COCO_ENUM(Config);

/// @brief Calculates the 32-bit I2C_TIMINGR register value according to STM32G4 Reference Manual (RM0440).
/// @returns 0 if no valid timing configuration exists for the given parameters.
constexpr uint32_t TIMINGR(Hertz<> clock, Nanoseconds<> riseTime, Nanoseconds<> fallTime,
    bool analogFilter, int digitalFilter, Hertz<> i2cFreq)
{
    // Validate input ranges
    if (digitalFilter < 0 || digitalFilter > 15) {
        return 0;
    }

    // Determine I2C bus specification limits in nanoseconds
    int32_t t_hd_dat_min_ns = 0; // Minimum data hold time
    int32_t t_su_dat_min_ns = 0; // Minimum data setup time
    int32_t t_low_min_ns    = 0; // Minimum SCL low period
    int32_t t_high_min_ns   = 0; // Minimum SCL high period

    if (i2cFreq <= 100kHz) {
        // Standard Mode (Sm, up to 100 kHz)
        if (riseTime > 1000ns || fallTime > 300ns) return 0;
        t_hd_dat_min_ns = 0;
        t_su_dat_min_ns = 250;
        t_low_min_ns    = 4700;
        t_high_min_ns   = 4000;
    } else if (i2cFreq <= 400kHz) {
        // Fast Mode (Fm, up to 400 kHz)
        if (riseTime > 300ns || fallTime > 300ns) return 0;
        t_hd_dat_min_ns = 0;
        t_su_dat_min_ns = 100;
        t_low_min_ns    = 1300;
        t_high_min_ns   = 600;
    } else {
        // Fast Mode Plus (Fm+, up to 1 MHz)
        if (riseTime > 120ns || fallTime > 120ns) return 0;
        t_hd_dat_min_ns = 0;
        t_su_dat_min_ns = 50;
        t_low_min_ns    = 500;
        t_high_min_ns   = 260;
    }

    // Scale clock to kHz and use 10^6 ns/ms to prevent any 32-bit signed integer overflow
    constexpr int32_t NS_PER_MSEC = 1'000'000;
    const int32_t clk_khz = static_cast<int32_t>(clock.value / 1000);
    const int32_t dnf = static_cast<int32_t>(digitalFilter);

    const int32_t t_dnf_ns   = (dnf * NS_PER_MSEC) / clk_khz;
    const int32_t t_af_min_ns = analogFilter ? 50 : 0;
    const int32_t t_af_max_ns = analogFilter ? 260 : 0;

    // Internal synchronization delays (t_SYNC1 and t_SYNC2)
    const int32_t t_sync1_ns = fallTime.value + t_af_min_ns + t_dnf_ns + (2 * NS_PER_MSEC) / clk_khz;
    const int32_t t_sync2_ns = riseTime.value + t_af_min_ns + t_dnf_ns + (2 * NS_PER_MSEC) / clk_khz;

    const int32_t t_target_ns = 1'000'000'000 / static_cast<int32_t>(i2cFreq.value);
    const int32_t t_scl_core_target_ns = t_target_ns - t_sync1_ns - t_sync2_ns;

    if (t_scl_core_target_ns <= 0) {
        // Peripheral clock is too slow for the requested frequency and edge times
        return 0;
    }

    // Iterate over all possible 4-bit prescaler values (0..15) and search best value
    uint32_t best_timingr = 0;
    int32_t best_period_error_ns = INT32_MAX;
    for (uint32_t presc = 0; presc <= 15; ++presc) {
        const int32_t t_presc_ns = div_round(static_cast<int32_t>(presc + 1) * NS_PER_MSEC, clk_khz);
        if (t_presc_ns == 0) continue;

        // Calculate SDADEL (Data Hold Time)
        const int32_t sdadel_min_ns = t_hd_dat_min_ns + fallTime.value - t_af_min_ns - ((dnf + 3) * NS_PER_MSEC) / clk_khz;
        const int32_t sdadel = (sdadel_min_ns > 0) ? div_ceil(sdadel_min_ns, t_presc_ns) : 0;

        const int32_t sdadel_max_ns = t_low_min_ns - riseTime.value - t_af_max_ns - ((dnf + 4) * NS_PER_MSEC) / clk_khz;
        if (sdadel > 15 || (sdadel * t_presc_ns) > sdadel_max_ns) {
            continue;
        }

        // Calculate SCLDEL (Data Setup Time)
        const int32_t scldel_min_ns = riseTime.value + t_su_dat_min_ns;
        int32_t scldel = div_ceil(scldel_min_ns, t_presc_ns) - 1;
        if (scldel < 0) scldel = 0;
        if (scldel > 15) continue; // Prescaler too small for required data setup time

        // Total prescaled ticks required for (SCLH + 1) + (SCLL + 1)
        const int32_t total_ticks = div_round(t_scl_core_target_ns, t_presc_ns);
        if (total_ticks < 2 || total_ticks > 512) continue;

        // Allocate slack time primarily to the SCL low phase (matches STM32CubeMX behavior)
        int32_t sclh_ticks = div_ceil(t_high_min_ns, t_presc_ns) - 1;
        if (sclh_ticks < 1) sclh_ticks = 1;

        int32_t scll_ticks = total_ticks - sclh_ticks;
        const int32_t min_scll_ticks = div_ceil(t_low_min_ns, t_presc_ns);

        if (scll_ticks < min_scll_ticks) {
            scll_ticks = min_scll_ticks;
            sclh_ticks = total_ticks - scll_ticks;
        }

        // Ensure high phase still meets the minimum specification
        const int32_t min_sclh_ticks = div_ceil(t_high_min_ns, t_presc_ns);
        if (sclh_ticks < min_sclh_ticks) {
            sclh_ticks = min_sclh_ticks;
            scll_ticks = total_ticks - sclh_ticks;
        }

        const int32_t scll = scll_ticks - 1;
        const int32_t sclh = sclh_ticks - 1;

        if (scll < 0 || scll > 255 || sclh < 0 || sclh > 255) continue;

        // Evaluate period error against target period
        const int32_t actual_period_ns = t_sync1_ns + t_sync2_ns + (scll + 1 + sclh + 1) * t_presc_ns;
        const int32_t error_ns = std::abs(actual_period_ns - t_target_ns);

        // Prefer smallest prescaler (highest timing resolution) when error is equal
        if (error_ns < best_period_error_ns) {
            best_period_error_ns = error_ns;
            best_timingr = (presc << 28)
                | (scldel << 20)
                | (sdadel << 16)
                | (sclh << 8)
                | (scll);
        }
    }

    return best_timingr;
}

/// @brief Interrupt enable flags (CR1 register).
///
enum class Interrupt : uint32_t {
    NONE = 0,

    // transmit interrupt
    TX = I2C_CR1_TXIE,

    // receive interrupt
    RX = I2C_CR1_RXIE,

    // address matched (target mode)
    ADDRESS_MATCH = I2C_CR1_ADDRIE,

    // NACK received after a byte transmission
    NOT_ACKNOWLEDGE = I2C_CR1_NACKIE,

    // stop condition detected
    STOP_DETECTED = I2C_CR1_STOPIE,

    // transfer complete
    TRANSFER_COMPLETE = I2C_CR1_TCIE,

    // reload (is same flag as TRANSFER_COMPLETE)
    RELOAD = I2C_CR1_TCIE,

    // interrupt on error (bus error, arbitration lost, overrun/underrun, PEC error, timeout)
    ERROR = I2C_CR1_ERRIE,

    ALL = TX | RX | ADDRESS_MATCH | NOT_ACKNOWLEDGE | STOP_DETECTED | TRANSFER_COMPLETE | ERROR
};
COCO_ENUM(Interrupt)


/// @brief Status flags (ISR register).
///
enum class Status : uint32_t {
    NONE = 0,

    // transmit data register empty (cleared by writing to TXDR)
    TX_EMPTY = I2C_ISR_TXE,

    // transmit data register empty and needs to be written (cleared by writing to TXDR)
    TX = I2C_ISR_TXIS,

    // receive data register not empty and needs to be read (cleared by reading RXDR)
    RX = I2C_ISR_RXNE,

    // address matched (target mode)
    ADDRESS_MATCH = I2C_ISR_ADDR,

    // NACK received after a byte transmission
    NOT_ACKNOWLEDGE = I2C_ISR_NACKF,

    // stop condition detected
    STOP_DETECTED = I2C_ISR_STOPF,

    // transfer complete (controller mode)
    TRANSFER_COMPLETE = I2C_ISR_TC,

    // reload after NBYTES were transferred (controller mode and target mode when TARGET_BYTE_CONTROL is set)
    RELOAD = I2C_ISR_TCR,

    // bus error (misplaced start/stop, unexpected SCL low, etc.)
    BUS_ERROR = I2C_ISR_BERR,

    // arbitration lost error
    ARBITRATION_LOST = I2C_ISR_ARLO,

    // overrun/underrun error
    OVERRUN = I2C_ISR_OVR,
    UNDERRUN = I2C_ISR_OVR,

    // timeout error
    TIMEOUT = I2C_ISR_TIMEOUT,

    BUSY = I2C_ISR_BUSY,

    DIRECTION_READ = I2C_ISR_DIR,
    DIRECTION_WRITE = 0,
    DIRECTION_MASK = I2C_ISR_DIR,

    ADDRESS_MASK = I2C_ISR_ADDCODE_Msk,
};
COCO_ENUM(Status)

inline int getAddress(const Status &status) {
    return int(status & Status::ADDRESS_MASK) >> I2C_ISR_ADDCODE_Pos;
}


/// @brief DMA request flags (CR1 register).
///
enum class DmaRequest : uint32_t {
    NONE = 0,

    // receive DMA request
    RX = I2C_CR1_RXDMAEN,

    // transmit DMA request
    TX = I2C_CR1_TXDMAEN,

    RX_TX = RX | TX,

    ALL = RX_TX
};
COCO_ENUM(DmaRequest)


/// @brief Wrapper for I2C registers
///
struct Instance {
    I2C_TypeDef *i2c;


    I2C_TypeDef *operator ->() const {return i2c;}
    operator I2C_TypeDef *() const {return i2c;}

    /// @brief Configure the I2C (set CR1, CR2 and TIMINGR).
    /// @param config Configuration
    /// @param timing TIMINGR register value
    /// @param interrupts Interrupts to enable
    /// @param dmaRequests DMA requests to enable
    /// @return *this
    auto &configure(Config config, uint32_t timing,
        Interrupt interrupts = Interrupt::NONE, DmaRequest dmaRequests = DmaRequest::NONE)
    {
        i2c->TIMINGR = timing;
        auto cr1 = uint32_t(config) | uint32_t(interrupts) | uint32_t(dmaRequests);
        i2c->CR1 = cr1;
        return *this;
    }

    /// @brief Enable the I2C.
    /// @return *this
    auto &enable() {
        i2c->CR1 = i2c->CR1 | I2C_CR1_PE;
        return *this;
    }

    /// @brief Disable the I2C.
    /// @return *this
    auto &disable() {
        i2c->CR1 = i2c->CR1 & ~I2C_CR1_PE;
        return *this;
    }

    /// @brief Combination of configure() and enable().
    /// @param config Configuration
    /// @param timing TIMINGR register value
    /// @param interrupts Interrupts to enable
    /// @param dmaRequests DMA requests to enable
    /// @return *this
    auto &enable(Config config, uint32_t timing,
        Interrupt interrupts = Interrupt::NONE, DmaRequest dmaRequests = DmaRequest::NONE)
    {
        return configure(config | Config(I2C_CR1_PE), timing, interrupts, dmaRequests);
    }

    /// @brief Enable interrupts.
    /// @param interrupts Interrupt flags to set
    /// @return *this
    auto &enable(Interrupt interrupts) {
        i2c->CR1 = i2c->CR1 | uint32_t(interrupts);
        return *this;
    }

    /// @brief Disable interrupts.
    /// @param interrupts Interrupt flags to clear
    /// @return *this
    auto &disable(Interrupt interrupts) {
        i2c->CR1 = i2c->CR1 & ~uint32_t(interrupts);
        return *this;
    }

    /// @brief Get the currently enabled Interrupts.
    /// @return Enabled interrupts
    Interrupt interrupts() const {
        return Interrupt(i2c->CR1) & Interrupt::ALL;
    }

    /// @brief Get status flags.
    /// @return Current status flags
    Status status() const {
        return Status(i2c->ISR);
    }

    /// @brief Clear status flags.
    /// Note that not all flags can be cleared
    /// @param status Status flags to clear
    /// @return *this
    auto &clear(Status status) {
        i2c->ICR = uint32_t(status);
        return *this;
    }

    /// @brief Flush the transmit data register (TXDR).
    /// @return *this
    auto &flushTx() {
        i2c->ISR |= I2C_ISR_TXE;
        return *this;
    }

    /// @brief Wait until reload flag (TCR) disappears to prevent interrupt tail-chaining delay
    ///
    void waitReload() {
        while (i2c->ISR & I2C_ISR_TCR);
    }

    /// @brief Wait until tranfer complete flag (TC) disappears to prevent interrupt tail-chaining delay
    ///
    void waitTransferComplete() {
        while (i2c->ISR & I2C_ISR_TC);
    }
};


/// @brief I2C info
///
struct Info {
    using Instance = i2c::Instance;

    // registers
    I2C_TypeDef *i2c;

    // reset and clock control
    rcc::I2cInfo rcc;

    // interrupt request index
    uint8_t irq;

    // First DMA request index
    uint8_t drq;


    /// @brief Enable clock and return an instance wrapper.
    /// @return Instance (wrapper for registers)
    Instance enableClock() const {
        rcc.enableClock();
        return {i2c};
    }

    /// @brief Map a DMA channel to the RX channel of the I2C
    ///
    template <dma::Feature F2>
    void mapRx(const dma::Info<F2> &dmaInfo) const;

    /// @brief Map a DMA channel to the TX channel of the I2C
    ///
    template <dma::Feature F2>
    void mapTx(const dma::Info<F2> &dmaInfo) const;

    /// @brief Map DMA channels to the RX and TX channels of the I2C
    ///
    template <dma::Feature F2>
    void map(const dma::DualInfo<F2> &dmaInfo) const;
};

} // namespace i2c
} // namespace coco
