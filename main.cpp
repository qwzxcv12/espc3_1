#include <stdio.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"

static const char *TAG = "SI4464_4BAND";

#define PIN_SI446X_NSEL  GPIO_NUM_21
#define PIN_SI446X_SDN   GPIO_NUM_20
#define PIN_SI446X_NIRQ  GPIO_NUM_10
#define PIN_SI446X_MISO  GPIO_NUM_6
#define PIN_SI446X_SCLK  GPIO_NUM_8
#define PIN_SI446X_MOSI  GPIO_NUM_7

#define CMD_POWER_UP         0x02
#define CMD_SET_PROPERTY     0x11
#define CMD_GET_MODEM_STATUS 0x22
#define CMD_START_RX         0x32
#define CMD_CHANGE_STATE     0x34
#define CMD_READ_CMD_BUFF    0x44

typedef struct {
    const char *name;
    uint8_t band;
    uint8_t inte;
    uint8_t frac2;
    uint8_t frac1;
    uint8_t frac0;
} rf_band_t;

static const rf_band_t BANDS[] = {
    { "315.00M", 0x0B, 0x3F, 0x00, 0x00, 0x00 },
    { "433.42M", 0x0A, 0x39, 0x06, 0x50, 0x8D },
    { "433.92M", 0x0A, 0x39, 0x06, 0xD9, 0x16 },
    { "868.35M", 0x08, 0x39, 0x07, 0x1E, 0xB8 },
};

static spi_device_handle_t si_spi = NULL;

static void si446x_init_gpio_and_spi(void) {
    gpio_reset_pin(PIN_SI446X_NSEL);
    gpio_reset_pin(PIN_SI446X_SDN);
    gpio_reset_pin(PIN_SI446X_NIRQ);
    gpio_reset_pin(PIN_SI446X_MISO);
    gpio_reset_pin(PIN_SI446X_SCLK);
    gpio_reset_pin(PIN_SI446X_MOSI);

    gpio_set_direction(PIN_SI446X_NSEL, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_SI446X_NSEL, 1);

    gpio_set_direction(PIN_SI446X_SDN, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_SI446X_SDN, 1);

    gpio_set_direction(PIN_SI446X_NIRQ, GPIO_MODE_INPUT);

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
    devcfg.spics_io_num = -1;
    devcfg.queue_size = 4;

    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_CH_AUTO));
    ESP_ERROR_CHECK(spi_bus_add_device(SPI2_HOST, &devcfg, &si_spi));
}

static bool si446x_wait_cts(uint8_t *rx_buf, size_t rx_len) {
    for (int attempt = 0; attempt < 100; attempt++) {
        uint8_t tx[16] = {0};
        uint8_t rx[16] = {0};
        tx[0] = CMD_READ_CMD_BUFF;

        spi_transaction_t t = {};
        t.length = (2 + rx_len) * 8;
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

static bool si446x_cmd(const uint8_t *cmd, size_t cmd_len, uint8_t *resp, size_t resp_len) {
    spi_transaction_t t = {};
    t.length = cmd_len * 8;
    t.tx_buffer = cmd;

    gpio_set_level(PIN_SI446X_NSEL, 0);
    ESP_ERROR_CHECK(spi_device_polling_transmit(si_spi, &t));
    gpio_set_level(PIN_SI446X_NSEL, 1);

    return si446x_wait_cts(resp, resp_len);
}

static void si446x_reset_and_powerup(void) {
    gpio_set_level(PIN_SI446X_SDN, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(PIN_SI446X_SDN, 0);
    vTaskDelay(pdMS_TO_TICKS(20));

    const uint8_t power_up[] = { CMD_POWER_UP, 0x01, 0x00, 0x01, 0xC9, 0xC3, 0x80 };
    if (!si446x_cmd(power_up, sizeof(power_up), NULL, 0)) {
        ESP_LOGE(TAG, "POWER_UP failed!");
    }
}

static int si446x_scan_band(const rf_band_t *b) {
    const uint8_t clkgen[] = { CMD_SET_PROPERTY, 0x20, 0x01, 0x51, b->band };
    si446x_cmd(clkgen, sizeof(clkgen), NULL, 0);

    const uint8_t freq[] = { CMD_SET_PROPERTY, 0x40, 0x04, 0x00, b->inte, b->frac2, b->frac1, b->frac0 };
    si446x_cmd(freq, sizeof(freq), NULL, 0);

    const uint8_t start_rx[] = { CMD_START_RX, 0x00, 0x00, 0x00, 0x00, 0x08, 0x08, 0x08 };
    si446x_cmd(start_rx, sizeof(start_rx), NULL, 0);
    vTaskDelay(pdMS_TO_TICKS(6));

    uint8_t st[8] = {0};
    const uint8_t get_modem[] = { CMD_GET_MODEM_STATUS, 0x00 };
    int rssi = -134;
    if (si446x_cmd(get_modem, sizeof(get_modem), st, sizeof(st))) {
        rssi = ((int)st[2] / 2) - 134;
    }

    const uint8_t ready[] = { CMD_CHANGE_STATE, 0x03 };
    si446x_cmd(ready, sizeof(ready), NULL, 0);
    return rssi;
}

extern "C" void app_main(void) {
    vTaskDelay(pdMS_TO_TICKS(1500));
    ESP_LOGI(TAG, "=== Si4464 4-Band Scanner (315 / 433.42 / 433.92 / 868.35 MHz) ===");

    si446x_init_gpio_and_spi();
    si446x_reset_and_powerup();

    while (1) {
        int best_idx = 0;
        int best_rssi = -200;
        printf("Scan: ");
        for (int i = 0; i < 4; i++) {
            int rssi = si446x_scan_band(&BANDS[i]);
            if (rssi > best_rssi) {
                best_rssi = rssi;
                best_idx = i;
            }
            printf("%s=%d ", BANDS[i].name, rssi);
        }
        printf("| Peak: %s (%d dBm)\n", BANDS[best_idx].name, best_rssi);
        vTaskDelay(pdMS_TO_TICKS(200));
    }
}
