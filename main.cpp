#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"

static const char *TAG = "SI4464_315";

// ============================================================================
// Pinout: ESP32-C3 SuperMini <-> Si4464 (QFN-20)
// ============================================================================
#define PIN_SI446X_NSEL    GPIO_NUM_21
#define PIN_SI446X_SDN     GPIO_NUM_20
#define PIN_SI446X_NIRQ    GPIO_NUM_10
#define PIN_SI446X_MISO    GPIO_NUM_6
#define PIN_SI446X_SCLK    GPIO_NUM_8
#define PIN_SI446X_MOSI    GPIO_NUM_7
#define PIN_SI446X_RXDATA  GPIO_NUM_5   // Connected to Si4464 GPIO3

// Si446x Commands
#define CMD_POWER_UP         0x02
#define CMD_SET_PROPERTY     0x11
#define CMD_GPIO_PIN_CFG     0x13
#define CMD_GET_MODEM_STATUS 0x22
#define CMD_START_RX         0x32
#define CMD_CHANGE_STATE     0x34
#define CMD_READ_CMD_BUFF    0x44

static spi_device_handle_t si_spi = NULL;
static QueueHandle_t rf_code_queue = NULL;
static volatile uint32_t edge_count = 0;
static volatile uint16_t sample_pulses[32] = {0};
static volatile uint8_t sample_idx = 0;

static void si446x_init_gpio_and_spi(void) {
    gpio_reset_pin(PIN_SI446X_NSEL);
    gpio_reset_pin(PIN_SI446X_SDN);
    gpio_reset_pin(PIN_SI446X_NIRQ);
    gpio_reset_pin(PIN_SI446X_MISO);
    gpio_reset_pin(PIN_SI446X_SCLK);
    gpio_reset_pin(PIN_SI446X_MOSI);
    gpio_reset_pin(PIN_SI446X_RXDATA);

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

static void si446x_set_ook_freq(bool is_433) {
    const uint8_t ready[] = { CMD_CHANGE_STATE, 0x03 };
    si446x_cmd(ready, sizeof(ready), NULL, 0);

    if (is_433) {
        const uint8_t band[] = { CMD_SET_PROPERTY, 0x20, 0x01, 0x51, 0x0A };
        const uint8_t freq[] = { CMD_SET_PROPERTY, 0x40, 0x04, 0x00, 0x39, 0x06, 0xD9, 0x16 };
        si446x_cmd(band, sizeof(band), NULL, 0);
        si446x_cmd(freq, sizeof(freq), NULL, 0);
    } else {
        const uint8_t band[] = { CMD_SET_PROPERTY, 0x20, 0x01, 0x51, 0x0B };
        const uint8_t freq[] = { CMD_SET_PROPERTY, 0x40, 0x04, 0x00, 0x3F, 0x00, 0x00, 0x00 };
        si446x_cmd(band, sizeof(band), NULL, 0);
        si446x_cmd(freq, sizeof(freq), NULL, 0);
    }

    const uint8_t start_rx[] = { CMD_START_RX, 0x00, 0x00, 0x00, 0x00, 0x08, 0x08, 0x08 };
    si446x_cmd(start_rx, sizeof(start_rx), NULL, 0);
}

static void si446x_start_ook_init(void) {
    gpio_set_level(PIN_SI446X_SDN, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(PIN_SI446X_SDN, 0);
    vTaskDelay(pdMS_TO_TICKS(20));

    // 1. POWER_UP (30 MHz XTAL)
    const uint8_t power_up[] = { CMD_POWER_UP, 0x01, 0x00, 0x01, 0xC9, 0xC3, 0x80 };
    if (!si446x_cmd(power_up, sizeof(power_up), NULL, 0)) {
        ESP_LOGE(TAG, "POWER_UP failed!");
        return;
    }

    // 2. GPIO_PIN_CFG: GPIO0=RX_STATE, GPIO2=TX_STATE, GPIO3=RX_DATA (-> ESP GPIO5)
    const uint8_t gpio_cfg[] = { CMD_GPIO_PIN_CFG, 0x21, 0x00, 0x20, 0x14, 0x00, 0x00, 0x00 };
    si446x_cmd(gpio_cfg, sizeof(gpio_cfg), NULL, 0);

    // 3. OOK Direct Mode + Data Rate + AGC + OOK Slicer
    const uint8_t mod_type[] = { CMD_SET_PROPERTY, 0x20, 0x01, 0x00, 0x09 };
    const uint8_t data_rate[] = { CMD_SET_PROPERTY, 0x20, 0x03, 0x03, 0x00, 0x27, 0x10 };
    const uint8_t agc_ctrl[] = { CMD_SET_PROPERTY, 0x20, 0x01, 0x35, 0xE0 };
    const uint8_t ook_pdtc[] = { CMD_SET_PROPERTY, 0x20, 0x02, 0x40, 0x29, 0x0C };
    si446x_cmd(mod_type, sizeof(mod_type), NULL, 0);
    si446x_cmd(data_rate, sizeof(data_rate), NULL, 0);
    si446x_cmd(agc_ctrl, sizeof(agc_ctrl), NULL, 0);
    si446x_cmd(ook_pdtc, sizeof(ook_pdtc), NULL, 0);

    si446x_set_ook_freq(false); // Start at 315 MHz
    ESP_LOGI(TAG, "Si4464 Dual-Band OOK (315 & 433.92 MHz) ready.");
}

static void IRAM_ATTR rxdata_isr_handler(void *arg) {
    static int64_t last_time = 0;
    static uint32_t code = 0;
    static uint8_t bit_count = 0;
    static uint32_t high_dur = 0;
    static bool synced = false;

    edge_count++;
    int64_t now = esp_timer_get_time();
    uint32_t dur = (uint32_t)(now - last_time);
    last_time = now;

    if (sample_idx < 32 && dur > 50 && dur < 30000) {
        sample_pulses[sample_idx++] = (uint16_t)dur;
    }

    int level = gpio_get_level(PIN_SI446X_RXDATA);
    if (level == 1) {
        if (dur > 4000 && dur < 20000) {
            synced = true;
            code = 0;
            bit_count = 0;
        } else if (synced && high_dur > 150 && high_dur < 2000 && dur > 150 && dur < 2000) {
            code <<= 1;
            if (high_dur > dur) code |= 1;
            bit_count++;
            if (bit_count == 24) {
                BaseType_t woken = pdFALSE;
                xQueueSendFromISR(rf_code_queue, &code, &woken);
                synced = false;
                bit_count = 0;
                if (woken) portYIELD_FROM_ISR();
            }
        } else {
            synced = false;
            bit_count = 0;
        }
    } else {
        high_dur = dur;
    }
}

static void init_rxdata_interrupt(void) {
    rf_code_queue = xQueueCreate(16, sizeof(uint32_t));

    gpio_config_t io_conf = {};
    io_conf.intr_type = GPIO_INTR_ANYEDGE;
    io_conf.mode = GPIO_MODE_INPUT;
    io_conf.pin_bit_mask = (1ULL << PIN_SI446X_RXDATA);
    io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io_conf.pull_up_en = GPIO_PULLUP_DISABLE;
    ESP_ERROR_CHECK(gpio_config(&io_conf));

    ESP_ERROR_CHECK(gpio_install_isr_service(0));
    ESP_ERROR_CHECK(gpio_isr_handler_add(PIN_SI446X_RXDATA, rxdata_isr_handler, NULL));
}

extern "C" void app_main(void) {
    vTaskDelay(pdMS_TO_TICKS(1500));
    ESP_LOGI(TAG, "=== Si4464 315.00 MHz Remote Learner ===");

    si446x_init_gpio_and_spi();
    si446x_start_ook_init();
    init_rxdata_interrupt();

    uint32_t learned[16] = {0};
    int learned_count = 0;
    uint32_t last_code = 0;
    int64_t last_print_us = 0;
    bool is_433 = false;

    uint32_t rx_code = 0;
    while (1) {
        if (xQueueReceive(rf_code_queue, &rx_code, pdMS_TO_TICKS(1000))) {
            int64_t now = esp_timer_get_time();
            if (rx_code == last_code && (now - last_print_us) < 400000) continue;
            last_code = rx_code;
            last_print_us = now;

            int found = -1;
            for (int i = 0; i < learned_count; i++) {
                if (learned[i] == rx_code) { found = i; break; }
            }
            if (found >= 0) {
                ESP_LOGI(TAG, "[NUT #%d] Ma: 0x%06lX (Addr: 0x%05lX, Key: 0x%lX)",
                         found + 1, (unsigned long)rx_code,
                         (unsigned long)(rx_code >> 4), (unsigned long)(rx_code & 0xF));
            } else if (learned_count < 16) {
                learned[learned_count++] = rx_code;
                ESP_LOGI(TAG, "[HOC MOI -> NUT #%d] Ma: 0x%06lX (Addr: 0x%05lX, Key: 0x%lX)",
                         learned_count, (unsigned long)rx_code,
                         (unsigned long)(rx_code >> 4), (unsigned long)(rx_code & 0xF));
            }
        } else {
            uint32_t edges = edge_count;
            edge_count = 0;
            uint8_t st[8] = {0};
            const uint8_t get_modem[] = { CMD_GET_MODEM_STATUS, 0x00 };
            int rssi_dbm = -134;
            if (si446x_cmd(get_modem, sizeof(get_modem), st, sizeof(st))) {
                rssi_dbm = ((int)st[2] / 2) - 134;
            }
            if (sample_idx > 0) {
                uint8_t n = sample_idx;
                printf("[%s] RSSI=%d dBm | Edges=%lu | Pulses(us): ",
                       is_433 ? "433.92M" : "315.00M", rssi_dbm, (unsigned long)edges);
                for (uint8_t i = 0; i < n; i++) printf("%u ", sample_pulses[i]);
                printf("\n");
                sample_idx = 0;
            } else {
                ESP_LOGI(TAG, "[%s] RSSI=%d dBm | Edges=0",
                         is_433 ? "433.92M" : "315.00M", rssi_dbm);
            }
            is_433 = !is_433;
            si446x_set_ook_freq(is_433);
        }
    }
}
