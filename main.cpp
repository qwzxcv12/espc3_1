#include <stdio.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"

static const char *TAG = "CC1101_TEST";

// ============================================================================
// Pinout: ESP32-C3 SuperMini <-> CC1101
// ============================================================================
#define PIN_CC1101_CSN   GPIO_NUM_21
#define PIN_CC1101_GDO0  GPIO_NUM_20
#define PIN_CC1101_GDO2  GPIO_NUM_10
#define PIN_CC1101_MISO  GPIO_NUM_6   // SO
#define PIN_CC1101_SCLK  GPIO_NUM_8   // SCLK
#define PIN_CC1101_MOSI  GPIO_NUM_7   // SI

// ============================================================================
// CC1101 SPI Flags, Strobes & Registers
// ============================================================================
#define CC1101_WRITE_SINGLE  0x00
#define CC1101_READ_SINGLE   0x80
#define CC1101_READ_BURST    0xC0  // Required for Status Registers (0x30 - 0x3D)

// Command Strobes
#define CC1101_SRES          0x30  // Reset chip
#define CC1101_SRX           0x34  // Enable RX
#define CC1101_SIDLE         0x36  // Exit RX / TX, turn off frequency synthesizer

// Config Registers (for Read/Write test)
#define CC1101_REG_PKTLEN    0x06
#define CC1101_REG_FREQ2     0x0D

// Status Registers (0x30 - 0x3D)
#define CC1101_STAT_PARTNUM    0x30  // Expected: 0x00
#define CC1101_STAT_VERSION    0x31  // Expected: 0x14 (or 0x04)
#define CC1101_STAT_RSSI       0x34
#define CC1101_STAT_MARCSTATE  0x35  // 0x01 = IDLE, 0x0D = RX

static spi_device_handle_t cc1101_spi = NULL;

static void cc1101_init_gpio_and_spi(void) {
    // Reset all pins to clear any default UART0 / strapping / peripheral mux
    gpio_reset_pin(PIN_CC1101_CSN);
    gpio_reset_pin(PIN_CC1101_GDO0);
    gpio_reset_pin(PIN_CC1101_GDO2);
    gpio_reset_pin(PIN_CC1101_MISO);
    gpio_reset_pin(PIN_CC1101_SCLK);
    gpio_reset_pin(PIN_CC1101_MOSI);

    // Manual CSN output (HIGH = idle)
    gpio_set_direction(PIN_CC1101_CSN, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_CC1101_CSN, 1);

    // Configure GDO0 and GDO2 as inputs
    gpio_config_t io_conf = {};
    io_conf.intr_type = GPIO_INTR_DISABLE;
    io_conf.mode = GPIO_MODE_INPUT;
    io_conf.pin_bit_mask = (1ULL << PIN_CC1101_GDO0) | (1ULL << PIN_CC1101_GDO2);
    io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io_conf.pull_up_en = GPIO_PULLUP_DISABLE;
    ESP_ERROR_CHECK(gpio_config(&io_conf));

    // Configure SPI2_HOST (FSPI) with manual CSN (-1)
    spi_bus_config_t buscfg = {};
    buscfg.mosi_io_num = PIN_CC1101_MOSI;
    buscfg.miso_io_num = PIN_CC1101_MISO;
    buscfg.sclk_io_num = PIN_CC1101_SCLK;
    buscfg.quadwp_io_num = -1;
    buscfg.quadhd_io_num = -1;
    buscfg.max_transfer_sz = 64;

    spi_device_interface_config_t devcfg = {};
    devcfg.clock_speed_hz = 1 * 1000 * 1000; // 1 MHz safe for initial test
    devcfg.mode = 0;                         // SPI Mode 0 (CPOL=0, CPHA=0)
    devcfg.spics_io_num = -1;                // Manual CSN control
    devcfg.queue_size = 4;

    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_CH_AUTO));
    ESP_ERROR_CHECK(spi_bus_add_device(SPI2_HOST, &devcfg, &cc1101_spi));
}

static bool cc1101_cs_select(void) {
    gpio_set_level(PIN_CC1101_CSN, 0);
    // CC1101 datasheet: wait for SO (MISO) to go LOW after CSN goes LOW
    for (int i = 0; i < 5000; i++) {
        if (gpio_get_level(PIN_CC1101_MISO) == 0) {
            return true;
        }
        esp_rom_delay_us(1);
    }
    return false;
}

static void cc1101_cs_deselect(void) {
    gpio_set_level(PIN_CC1101_CSN, 1);
}

static uint8_t cc1101_strobe(uint8_t strobe) {
    uint8_t tx = strobe;
    uint8_t rx = 0;
    spi_transaction_t t = {};
    t.length = 8;
    t.tx_buffer = &tx;
    t.rx_buffer = &rx;
    cc1101_cs_select();
    ESP_ERROR_CHECK(spi_device_polling_transmit(cc1101_spi, &t));
    cc1101_cs_deselect();
    return rx; // Status byte
}

static uint8_t cc1101_read_reg(uint8_t addr, bool is_status_reg) {
    uint8_t tx[2] = {
        (uint8_t)(addr | (is_status_reg ? CC1101_READ_BURST : CC1101_READ_SINGLE)),
        0x00
    };
    uint8_t rx[2] = {0, 0};

    spi_transaction_t t = {};
    t.length = 16; // 2 bytes: header + dummy
    t.tx_buffer = tx;
    t.rx_buffer = rx;
    cc1101_cs_select();
    ESP_ERROR_CHECK(spi_device_polling_transmit(cc1101_spi, &t));
    cc1101_cs_deselect();
    return rx[1];
}

static void cc1101_write_reg(uint8_t addr, uint8_t value) {
    uint8_t tx[2] = { (uint8_t)(addr | CC1101_WRITE_SINGLE), value };
    spi_transaction_t t = {};
    t.length = 16;
    t.tx_buffer = tx;
    cc1101_cs_select();
    ESP_ERROR_CHECK(spi_device_polling_transmit(cc1101_spi, &t));
    cc1101_cs_deselect();
}

extern "C" void app_main(void) {
    // Wait briefly for USB Serial/JTAG to enumerate
    vTaskDelay(pdMS_TO_TICKS(1500));

    ESP_LOGI(TAG, "=== ESP32-C3 SuperMini <-> CC1101 Test ===");
    ESP_LOGI(TAG, "Pins: CSN=%d, SCLK=%d, MOSI(SI)=%d, MISO(SO)=%d, GDO0=%d, GDO2=%d",
             PIN_CC1101_CSN, PIN_CC1101_SCLK, PIN_CC1101_MOSI,
             PIN_CC1101_MISO, PIN_CC1101_GDO0, PIN_CC1101_GDO2);

    cc1101_init_gpio_and_spi();
    vTaskDelay(pdMS_TO_TICKS(10));

    // 1. Reset CC1101
    cc1101_strobe(CC1101_SRES);
    vTaskDelay(pdMS_TO_TICKS(10));

    // 2. Read PARTNUM & VERSION
    uint8_t partnum = cc1101_read_reg(CC1101_STAT_PARTNUM, true);
    uint8_t version = cc1101_read_reg(CC1101_STAT_VERSION, true);
    ESP_LOGI(TAG, "PARTNUM = 0x%02X (expected 0x00)", partnum);
    ESP_LOGI(TAG, "VERSION = 0x%02X (expected 0x14 or 0x04)", version);

    if (partnum == 0x00 && (version == 0x14 || version == 0x04)) {
        ESP_LOGI(TAG, "[OK] CC1101 SPI communication verified!");
    } else {
        ESP_LOGE(TAG, "[FAIL] Unexpected PARTNUM/VERSION. Check 3.3V power & SPI wiring.");
    }

    // 3. Test Config Register Write/Read
    cc1101_write_reg(CC1101_REG_PKTLEN, 0x2A);
    uint8_t pktlen_read = cc1101_read_reg(CC1101_REG_PKTLEN, false);
    ESP_LOGI(TAG, "Write/Read PKTLEN: wrote 0x2A, read 0x%02X -> %s",
             pktlen_read, (pktlen_read == 0x2A) ? "OK" : "FAIL");

    // 4. Test State Transition: IDLE -> RX and monitor RSSI
    cc1101_strobe(CC1101_SIDLE);
    vTaskDelay(pdMS_TO_TICKS(5));
    uint8_t state_idle = cc1101_read_reg(CC1101_STAT_MARCSTATE, true) & 0x1F;

    cc1101_strobe(CC1101_SRX);
    vTaskDelay(pdMS_TO_TICKS(5));
    uint8_t state_rx = cc1101_read_reg(CC1101_STAT_MARCSTATE, true) & 0x1F;
    ESP_LOGI(TAG, "MARCSTATE: IDLE=0x%02X (exp 0x01), RX=0x%02X (exp 0x0D)", state_idle, state_rx);

    while (1) {
        uint8_t rssi_raw = cc1101_read_reg(CC1101_STAT_RSSI, true);
        int rssi_dbm = (rssi_raw >= 128) ? ((int)rssi_raw - 256) / 2 - 74 : ((int)rssi_raw / 2) - 74;
        int gdo0 = gpio_get_level(PIN_CC1101_GDO0);
        int gdo2 = gpio_get_level(PIN_CC1101_GDO2);
        ESP_LOGI(TAG, "RX RSSI: %d dBm (raw 0x%02X) | GDO0=%d GDO2=%d", rssi_dbm, rssi_raw, gdo0, gdo2);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
