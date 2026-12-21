/**
 * @file bus_dma.h
 * @brief Unified Bus DMA Engine — UART TX/RX separated, SPI/I2C transactional
 *
 * Design principle:
 *   UART is full-duplex at the hardware level — TX and RX are independent.
 *   cmd_task does TX (fire-and-forget), rx_task owns RX event queues and
 *   performs non-blocking reads only after a driver event.
 *   SPI and I2C are transactional — cmd_task does atomic write+read.
 *
 * Bus sharing:
 *   I2C: shared by (sda, scl) pins.  SPI: shared by (mosi, miso, sclk) pins.
 *   UART: each channel owns its port (no sharing needed).
 */

#ifndef BUS_DMA_H
#define BUS_DMA_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "driver/uart.h"
#include "driver/spi_master.h"
#include "driver/i2c_master.h"
/* config_mgr.h defines config_manifest_t for the RX pull-up transaction API.
 * Host test targets carry the component include path; the one target without
 * it pre-includes the header before this one. */
#if defined(__has_include)
#  if __has_include("config_mgr.h")
#    include "config_mgr.h"
#  endif
#else
#include "config_mgr.h"
#endif
#ifdef ESP_PLATFORM
#include "esp_adc/adc_oneshot.h"
#else
/* Host tests compile this header without the ESP-IDF esp_adc component. The
 * ADC context only needs opaque handles/enums; bus_dma.c itself is built for
 * the target with the real header. */
typedef void *adc_oneshot_unit_handle_t;
typedef int adc_unit_t;
typedef int adc_channel_t;
typedef int adc_atten_t;
typedef int adc_bitwidth_t;
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* === Bus type identifiers === */
#define BUS_TYPE_UART  1
#define BUS_TYPE_I2C   2
#define BUS_TYPE_SPI   3
/* Native USB Serial/JTAG used as a DATA bus (ESP32-C6 internal USB, GPIO12/13).
 *
 * Deliberately a separate type rather than "a UART with no pins": USB-Serial-JTAG
 * is not a UART controller.  It has no baud rate and no TX/RX GPIO to lease, and
 * it is driven by its own IDF driver.  Modelling it as UART would make the
 * resource planner lease a UART controller and report phantom pins -- the same
 * class of "resource report and runtime routing disagree" bug this file already
 * documents for UART0 in uart_init().
 *
 * bus_config is empty for this type: there is nothing to encode.  Only USB
 * accepts a zero-length config.
 *
 * It shares the physical USB endpoint with the console.  ESP-IDF supports that:
 * usb_serial_jtag_vfs_use_driver() routes console reads/writes through the same
 * driver, so logs and sensor traffic coexist. */
#define BUS_TYPE_USB   4
/* ADC is a transport-like channel: it owns a physical unit/channel/pin and
 * an attenuation/bit-width configuration, but has no TX/RX frames. The
 * scheduler never dispatches to it; it exists so a configured ADC channel
 * reaches ConfigResult success and can be read through the periph path. */
#define BUS_TYPE_ADC   5

/* === Bus config helper === */

/**
 * @brief Extract DMA enabled flag from bus_config raw bytes.
 *
 * Bus config byte layouts:
 *   UART: [tx_pin, rx_pin, baud×4(BE)] + optional flags byte at offset 6
 *   SPI:  [cs, mode, freq×4(BE), MOSI, MISO, SCLK] + optional flags byte
 *   I2C:  [sda, scl, addr, freq×4(BE)] + optional flags byte at offset 7
 *
 * @return true if DMA is enabled, true if flags byte is missing (default)
 */
static inline bool bus_config_get_dma_enabled(uint8_t bus_type,
                                               const uint8_t *bus_config,
                                               size_t bus_config_len)
{
    size_t flags_offset = 0;
    size_t min_len = 0;

    switch (bus_type) {
    case BUS_TYPE_UART: flags_offset = 6; min_len = 7;  break;
    case BUS_TYPE_I2C:  flags_offset = 7; min_len = 8;  break;
    case BUS_TYPE_SPI:  flags_offset = 6; min_len = 7;  break;
    /* USB has no DMA flag: the USB peripheral owns its own packet buffers and
     * there is no bus_config to read.  Report "DMA enabled" so a caller that
     * treats this as "use the large buffers" gets the streaming behaviour. */
    case BUS_TYPE_USB:  return true;
    case BUS_TYPE_ADC:  return false; /* ADC has no DMA lease */
    default: return true;
    }

    if (bus_config && bus_config_len >= min_len)
        return (bus_config[flags_offset] & 0x01) != 0;
    return true;  /* Flags byte missing, default to DMA enabled */
}

/* === Bus DMA context === */
typedef struct {
    uint8_t bus_type;
    bool dma_enabled;
    bool initialized;
    /* Planner-selected controller lease.  A negative value means use the
     * normal capability/default-pin allocation policy. */
    int32_t preferred_controller;
    SemaphoreHandle_t tx_mutex;
    /* RX event queue for the STREAM buses (UART and USB).  Both deliver
     * uart_event_t-shaped notifications to the worker, so rx_task has a single
     * wait path.  The name is kept for source compatibility with the host tests
     * and the existing UART plumbing. */
    QueueHandle_t uart_event_queue;

    union {
        struct {
            uart_port_t port;
            uint32_t    baud;
            int         tx_pin;
            int         rx_pin;
            int32_t     turnaround_us;  /* P2-2: Turnaround delay in us. 0=auto (Modbus 3.5 char), -1=none (full duplex), >0=manual. Default: 0 */
        } uart;
        struct {
            spi_host_device_t  host;
            spi_device_handle_t dev;
            int         cs_pin;
            int         mosi_pin;
            int         miso_pin;
            int         sclk_pin;
            uint32_t    freq;
            uint8_t     mode;
        } spi;
        struct {
            i2c_master_bus_handle_t bus_handle;
            i2c_master_dev_handle_t dev_handle;
            i2c_port_t port;
            uint8_t    addr;
            uint32_t   freq;
            int        sda_pin;
            int        scl_pin;
        } i2c;
        struct {
            /* USB-Serial-JTAG has no pin, port or baud.  Only a lease count,
             * because several logical channels may share the one endpoint. */
            uint32_t ref_count;
        } usb;
        struct {
            adc_oneshot_unit_handle_t unit_handle;
            adc_unit_t    unit;
            adc_channel_t channel;
            adc_atten_t   atten;
            adc_bitwidth_t bitwidth;
            int           pin;
        } adc;
    } cfg;
} bus_dma_ctx_t;

/* ==================================================================
 *  Lifecycle
 * ================================================================== */

esp_err_t bus_dma_init(bus_dma_ctx_t *ctx, uint8_t bus_type, bool dma_enabled,
                       const uint8_t *config, size_t config_len);

/* ==================================================================
 *  UART install-once lifecycle (WS-E)
 *
 *  Contract:
 *    - bus_dma_init*() installs a UART driver at most once per controller and
 *      then takes a lease on it.  A later init with different pins/baud on an
 *      installed controller reconfigures it in place
 *      (uart_param_config/uart_set_pin/uart_set_baudrate); it never
 *      delete+installs.
 *    - bus_dma_deinit() releases the lease only.  The driver stays resident so
 *      the next manifest rebuild is cheap.
 *    - bus_dma_uart_teardown() is the explicit, separate release.  Call it
 *      only when the controller is idle (a manifest no longer leases it, or
 *      the whole runtime is being torn down).  It refuses while leased.
 *    - bus_dma_uart_preinstall() installs/reconfigures without taking a lease,
 *      so a transaction can pay the one-time ~3 KB/driver cost before it
 *      suspends workers.  Resource preflight stays the caller's job.
 * ================================================================== */

/**
 * @brief Preinstall/reconfigure a UART controller without leasing it.
 *
 * Intended to run before bus_worker_suspend(): the one-time driver allocation
 * is then a separately gated step instead of landing inside apply_buses.
 *
 * @param tx_pin,rx_pin    data pins from the manifest channel
 * @param baud             baud rate
 * @param dma_enabled      DMA preference (LP_UART forces polled internally)
 * @param preferred_controller  planner-selected UART port, or -1 for the
 *                              default derivation policy
 * @param out_port         [out, optional] selected controller
 * @return ESP_OK when the controller is installed and configured, otherwise
 *         the driver error.  No lease is taken.
 */
esp_err_t bus_dma_uart_preinstall(uint8_t tx_pin, uint8_t rx_pin, uint32_t baud,
                                  bool dma_enabled, int32_t preferred_controller,
                                  uart_port_t *out_port);

/**
 * @brief Delete an idle UART controller's driver.
 *
 * @param port  controller previously installed by bus_dma_init*()/preinstall
 * @return ESP_OK (also when already torn down); ESP_ERR_INVALID_STATE when the
 *         port is still leased and must not be removed.
 * @note Does not touch the UART RX pull-up registry; direct callers must
 *       reconcile afterwards with the target manifest (or NULL).
 */
esp_err_t bus_dma_uart_teardown(uart_port_t port);

/* ==================================================================
 *  UART RX pull-up ownership
 *
 *  UART RX internal pull-up state is tracked per pin independently of
 *  uart_port_entry_t lifetime so a pin left behind by a removed or remapped
 *  channel can still be cleaned up.  The registry is protected by the
 *  configuration transaction lock: all callers run serialized under it.
 *
 *  prepare_manifest() runs before peripheral apply: it clears pull-ups on
 *  registered pins that are no longer UART RX in the new manifest, so a pin
 *  reassigned to another owner is released before that owner is configured.
 *  reconcile() runs after a successful apply, after rollback with the old
 *  manifest, and in safe state with an explicit empty target.  Neither
 *  function reads the active manifest from config_mgr.
 *
 *  The BOOT/factory-reset pin (HW_RESERVED_BOOT) is never cleared.  Pull-up
 *  failures are logged as WARN and never fail UART configuration.
 * ================================================================== */

/**
 * @brief Clear stale UART RX pull-ups before applying peripherals.
 *
 * Target RX pins are computed from enabled UART channels only.  Registered
 * pins outside that set are disabled with pullup_dis only (a pulldown set by
 * another owner is preserved) and removed from the registry.  Does not enable
 * pull-ups for new RX pins; the apply paths and reconcile() do that.
 */
void bus_dma_uart_pullup_prepare_manifest(const config_manifest_t *new_manifest);

/**
 * @brief Make UART RX pull-ups match target_manifest after apply/rollback.
 *
 * Enables and registers missing RX pins of enabled UART channels and clears
 * registered pins outside the target set (except the BOOT pin).  Pass NULL
 * for an explicit empty target (safe state or direct teardown).
 */
void bus_dma_uart_pullup_reconcile(const config_manifest_t *target_manifest);

/**
 * Initialize a bus while honoring a controller selected by the manifest
 * planner.  This is what preserves a compatible logical Channel's lease
 * across a manifest rebuild; -1 uses the legacy dynamic selection policy.
 */
esp_err_t bus_dma_init_preferred(bus_dma_ctx_t *ctx, uint8_t bus_type,
                                 bool dma_enabled, const uint8_t *config,
                                 size_t config_len, int32_t controller_id);
esp_err_t bus_dma_deinit(bus_dma_ctx_t *ctx);

/* ==================================================================
 *  UART: independent TX / RX (full-duplex hardware)
 * ================================================================== */

/**
 * @brief Write data to UART TX line.  Fire-and-forget — does not wait for
 *        any response.  Returns after TX FIFO is drained.
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_ARG if ctx is not UART
 */
esp_err_t bus_dma_write(bus_dma_ctx_t *ctx, const uint8_t *data, size_t len);

/**
 * @brief Read any available data from UART RX (DMA ring buffer or FIFO).
 *        Non-blocking — the bus worker calls this only after its event queue
 *        reports data; callers must not create a second UART reader.
 *
 * @return number of bytes read into buf (0 = nothing available)
 */
size_t bus_dma_read(bus_dma_ctx_t *ctx, uint8_t *buf, size_t buf_size);

/** Return the stream-bus driver event queue owned by this context (UART/USB). */
QueueHandle_t bus_dma_uart_event_queue(const bus_dma_ctx_t *ctx);

/**
 * @brief Discard any bytes already buffered by the transport.
 *
 * Exists because caller code used to reach into cfg.uart.port directly, which is
 * a union: on a USB context that reads the USB member as a UART port number and
 * flushes an unrelated (or invalid) peripheral.
 */
esp_err_t bus_dma_flush_input(const bus_dma_ctx_t *ctx);

/* ==================================================================
 *  SPI / I2C: transactional (write then read, atomic)
 * ================================================================== */

/**
 * @brief Execute an atomic write-then-read transaction on SPI or I2C.
 *        Not valid for UART (use bus_dma_write + bus_dma_read instead).
 *
 * @param ctx       Initialized SPI or I2C context
 * @param tx        Transmit data (NULL for read-only)
 * @param tx_len    Transmit length in bytes
 * @param rx        Receive buffer
 * @param rx_size   Receive buffer capacity
 * @param rx_len    [out] Actual bytes received
 *
 * @return ESP_OK on success
 */
esp_err_t bus_dma_transact(bus_dma_ctx_t *ctx,
                           const uint8_t *tx, size_t tx_len,
                           uint8_t *rx, size_t rx_size, size_t *rx_len);

/**
 * Probe an inclusive 7-bit I2C address range and collect ACKed addresses.
 *
 * Only valid on an initialized I2C context. The caller owns the output
 * buffer; *count is always set to the number of addresses written (0 on
 * error). A bus with no slave returns ESP_OK and *count==0: an empty scan is
 * a valid result, not a failure.
 */
esp_err_t bus_dma_i2c_scan(const bus_dma_ctx_t *ctx, uint8_t start_addr,
                           uint8_t end_addr, uint32_t timeout_ms,
                           uint8_t *addresses, size_t capacity, size_t *count);

/** Read one raw sample from a configured ADC channel. */
esp_err_t bus_dma_adc_read(const bus_dma_ctx_t *ctx, int *raw);

/**
 * @brief Initialize UART0 boot mode manager.
 *
 * MUST be called BEFORE any UART0 driver installation.
 * Checks BOOT button (GPIO0) state:
 *   - If held: UART0 reserved for download, enters wait loop (LED fast blink)
 *   - If released: UART0 available for data use
 *
 * @return true  if UART0 is available for data use
 * @return false if UART0 is reserved for firmware download mode
 */
bool bus_dma_uart0_boot_init(void);

/**
 * @brief Enter UART0 firmware download mode.
 *
 * Pulls GPIO0 low, enables RTC GPIO hold so it persists across reset,
 * then calls esp_restart(). ROM bootloader detects GPIO0 low and enters
 * UART0 serial download mode automatically.
 *
 * This function does not return.
 */
void bus_dma_uart0_enter_download(void) __attribute__((noreturn));

/**
 * @brief Check if UART0 is available for data use.
 * @return true if UART0 can be used as data serial port
 */
bool bus_dma_uart0_is_available(void);

#ifdef __cplusplus
}
#endif

#endif /* BUS_DMA_H */
