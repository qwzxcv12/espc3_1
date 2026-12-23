#include <stdio.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"

static const char *TAG = "SI446X_TEST";

// ============================================================================
// Pinout: ESP32-C3 SuperMini <-> Si4464/63/61/60 (QFN-20)
// ============================================================================
#define PIN_SI446X_NSEL  GPIO_NUM_21  // nSEL (CS)
#define PIN_SI446X_SDN   GPIO_NUM_20  // SDN (Shutdown: HIGH = off, LOW = active)
#define PIN_SI446X_NIRQ  GPIO_NUM_10  // nIRQ (Interrupt, active LOW)
#define PIN_SI446X_MISO  GPIO_NUM_6   // SDO
#define PIN_SI446X_SCLK  GPIO_NUM_8   // SCLK
#define PIN_SI446X_MOSI  GPIO_NUM_7   // SDI

// Si446x Commands
#define SI446X_CMD_PART_INFO     0x01
#define SI446X_CMD_READ_CMD_BUFF 0x44

static spi_device_handle_t si_spi = NULL;

static void si446x_init_gpio_and_spi(void) {
    gpio_reset_pin(PIN_SI446X_NSEL);
    gpio_reset_pin(PIN_SI446X_SDN);
    gpio_reset_pin(PIN_SI446X_NIRQ);
    gpio_reset_pin(PIN_SI446X_MISO);
    gpio_reset_pin(PIN_SI446X_SCLK);
    gpio_reset_pin(PIN_SI446X_MOSI);

    // nSEL = OUTPUT, idle HIGH
    gpio_set_direction(PIN_SI446X_NSEL, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_SI446X_NSEL, 1);

    // SDN = OUTPUT, start HIGH (shutdown)
    gpio_set_direction(PIN_SI446X_SDN, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_SI446X_SDN, 1);

    // nIRQ = INPUT
    gpio_set_direction(PIN_SI446X_NIRQ, GPIO_MODE_INPUT);

    // SPI2_HOST (Mode 0, 1 MHz)
    spi_bus_config_t buscfg = {};
    buscfg.mosi_io_num = PIN_SI446X_MOSI;
    buscfg.miso_io_num = PIN_SI446X_MISO;
    buscfg.sclk_io_num = PIN_SI446X_SCLK;
    buscfg.quadwp_io_num = -1;
    buscfg.quadhd_io_num = -1;
    buscfg.max_transfer_sz = 64;

    spi_device_interface_config_t devcfg = {};
    devcfg.clock_speed_hz = 1 * 1000 * 1000;
    devcfg.mode = 0;
    devcfg.spics_io_num = -1; // Manual nSEL
    devcfg.queue_size = 4;

    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_CH_AUTO));
    ESP_ERROR_CHECK(spi_bus_add_device(SPI2_HOST, &devcfg, &si_spi));
}

static void si446x_reset(void) {
    // Pulse SDN HIGH >= 10us, then LOW and wait for POR
    gpio_set_level(PIN_SI446X_SDN, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(PIN_SI446X_SDN, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
}

static bool si446x_wait_cts(uint8_t *rx_buf, size_t rx_len) {
    for (int attempt = 0; attempt < 50; attempt++) {
        uint8_t tx[16] = {0};
        uint8_t rx[16] = {0};
        tx[0] = SI446X_CMD_READ_CMD_BUFF;

        spi_transaction_t t = {};
        t.length = (2 + rx_len) * 8; // 0x44 + CTS + payload
        t.tx_buffer = tx;
        t.rx_buffer = rx;

        gpio_set_level(PIN_SI446X_NSEL, 0);
        ESP_ERROR_CHECK(spi_device_polling_transmit(si_spi, &t));
        gpio_set_level(PIN_SI446X_NSEL, 1);

        if (rx[1] == 0xFF) {
            if (rx_buf && rx_len > 0) {
                for (size_t i = 0; i < rx_len; i++) {
                    rx_buf[i] = rx[2 + i];
                }
            }
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    return false;
}

static bool si446x_get_part_info(uint8_t *out8) {
    uint8_t cmd = SI446X_CMD_PART_INFO;
    spi_transaction_t t = {};
    t.length = 8;
    t.tx_buffer = &cmd;

    gpio_set_level(PIN_SI446X_NSEL, 0);
    ESP_ERROR_CHECK(spi_device_polling_transmit(si_spi, &t));
    gpio_set_level(PIN_SI446X_NSEL, 1);

    return si446x_wait_cts(out8, 8);
}

extern "C" void app_main(void) {
    vTaskDelay(pdMS_TO_TICKS(1500));

    ESP_LOGI(TAG, "=== ESP32-C3 SuperMini <-> Si446x Test ===");
    ESP_LOGI(TAG, "Pins: nSEL=%d, SDN=%d, nIRQ=%d, SCLK=%d, SDI(MOSI)=%d, SDO(MISO)=%d",
             PIN_SI446X_NSEL, PIN_SI446X_SDN, PIN_SI446X_NIRQ,
             PIN_SI446X_SCLK, PIN_SI446X_MOSI, PIN_SI446X_MISO);

    si446x_init_gpio_and_spi();
    si446x_reset();

    uint8_t info[8] = {0};
    if (si446x_get_part_info(info)) {
        uint16_t part = ((uint16_t)info[1] << 8) | info[2];
        ESP_LOGI(TAG, "[OK] Si446x detected!");
        ESP_LOGI(TAG, "CHIPREV=0x%02X | PART=0x%04X (e.g. 4463/4464) | PBUILD=0x%02X | ROMID=0x%02X",
                 info[0], part, info[3], info[7]);
    } else {
        ESP_LOGE(TAG, "[FAIL] CTS timeout. Check 3.3V power, SDN (GPIO20), and SPI wiring.");
    }

    while (1) {
        ESP_LOGI(TAG, "nIRQ (GPIO%d) = %d", PIN_SI446X_NIRQ, gpio_get_level(PIN_SI446X_NIRQ));
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}
